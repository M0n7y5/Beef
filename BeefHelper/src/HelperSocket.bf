using System;
using System.IO;
using System.Net;
using System.Collections;
using System.Security.Cryptography;
using IDE;

namespace BeefHelper
{
	// The Unix domain socket a helper listens on, one per workspace, configuration and platform
	static class HelperSocket
	{
		public const int32 cProtocolVersion = 1;

		const int32 AF_UNIX = 1;
		const int32 O_RDWR = 2;
		const int32 O_CREAT = 0x40;
		const int32 O_CLOEXEC = 0x80000;
		const int32 LOCK_EX = 2;
		const int32 LOCK_NB = 4;

		[CRepr]
		struct SockAddrUnix
		{
			public uint16 sun_family;
			public char8[108] sun_path;
		}

		[CLink]
		static extern int32 unlink(char8* path);
		[CLink]
		static extern int32 open(char8* path, int32 flags, int32 mode);
		[CLink]
		static extern int32 flock(int32 fd, int32 operation);
		[CLink]
		static extern int32 mkdir(char8* path, int32 mode);
		[CLink]
		static extern uint32 getuid();
		[CLink]
		static extern int32 close(int32 fd);

		static int32 sLockFd = -1;

		// The workspace path as BuildApp normalizes a -workspace argument
		public static void NormalizeWorkspace(StringView arg, String outDir)
		{
			var relDir = scope String(arg);
			if ((relDir.EndsWith("\\")) || relDir.EndsWith("\""))
				relDir.RemoveToEnd(relDir.Length - 1);
			IDEUtils.FixFilePath(relDir);
			Path.GetFullPath(relDir, outDir);
			if ((outDir.Length > 1) && (outDir.EndsWith('/')))
				outDir.RemoveToEnd(outDir.Length - 1);
		}

		public static void GetDirectory(String outDir)
		{
			let runtimeDir = Environment.GetEnvironmentVariable("XDG_RUNTIME_DIR", .. scope .());
			if (!runtimeDir.IsEmpty)
				outDir.AppendF("{}/beefhelper", runtimeDir);
			else
				outDir.AppendF("/tmp/beefhelper-{}", getuid());
		}

		// <dir>/<workspace folder name>-<config>-<platform>-<first 16 hex digits of the MD5 of "<workspace>\n<config>\n<platform>">.sock
		public static void GetPath(StringView workspaceDir, StringView config, StringView platform, String outPath)
		{
			GetDirectory(outPath);

			let key = scope String()..AppendF("{}\n{}\n{}", workspaceDir, config, platform);
			let hash = MD5.Hash(.((uint8*)key.Ptr, key.Length));
			let hex = hash.ToString(.. scope .());

			var name = scope String();
			Path.GetFileName(workspaceDir, name);
			if (name.Length > 24)
				name.RemoveToEnd(24);
			for (var c in ref name.RawChars)
			{
				if (!c.IsLetterOrDigit && (c != '.') && (c != '_'))
					c = '-';
			}
			outPath.AppendF("/{}-{}-{}-{}.sock", name, config, platform, StringView(hex, 0, 16));
		}

		static bool FillAddr(StringView path, out SockAddrUnix addr, out int32 addrLen)
		{
			addr = default;
			addrLen = 0;
			if (path.Length >= addr.sun_path.Count)
				return false;
			addr.sun_family = (uint16)AF_UNIX;
			Internal.MemCpy(&addr.sun_path, path.Ptr, path.Length);
			addrLen = (int32)(offsetof(SockAddrUnix, sun_path) + path.Length + 1);
			return true;
		}

		public enum ListenError
		{
			PathTooLong,
			NoDirectory,
			AlreadyRunning,
			BindFailed
		}

		// The lock beside the socket is held for the process's life, so a socket with no lock behind it was left by a crash and is replaced
		public static Result<Socket, ListenError> Listen(StringView path)
		{
			let dir = Path.GetDirectoryPath(path, .. scope .());
			mkdir(dir, 0x1C0);
			if (!Directory.Exists(dir))
				return .Err(.NoDirectory);

			let lockPath = scope String()..AppendF("{}.lock", path);
			int32 fd = open(lockPath, O_RDWR | O_CREAT | O_CLOEXEC, 0x180);
			if (fd < 0)
				return .Err(.NoDirectory);
			if (flock(fd, LOCK_EX | LOCK_NB) != 0)
			{
				close(fd);
				return .Err(.AlreadyRunning);
			}
			sLockFd = fd;

			if (!FillAddr(path, var addr, var addrLen))
				return .Err(.PathTooLong);
			unlink(scope String(path));

			Socket.Init();
			let socket = new Socket();
			if (socket.OpenEx((Socket.SockAddr*)&addr, addrLen, .Stream, (Protocol)0, 8) case .Err)
			{
				delete socket;
				return .Err(.BindFailed);
			}
			return socket;
		}

		public static void RemoveSocket(StringView path)
		{
			unlink(scope String(path));
		}

		public static Result<Socket> Connect(StringView path)
		{
			if (!FillAddr(path, var addr, var addrLen))
				return .Err;
			Socket.Init();
			let socket = new Socket();
			socket.Blocking = true;
			if (socket.ConnectEx((Socket.SockAddr*)&addr, addrLen, .Stream, (Protocol)0) case .Err)
			{
				delete socket;
				return .Err;
			}
			return socket;
		}
	}

	class HelperConn
	{
		public Socket mSocket ~ delete _;
		public String mRecvBuffer = new .() ~ delete _;
		public String mSendBuffer = new .() ~ delete _;
		public bool mClosed;
		public int mId;

		// A signal or a full buffer is not the end of a connection
		static bool IsClosed(Socket.SocketError err)
		{
			switch (err)
			{
			case .WouldBlock, .Interrupted, .TimedOut, .InProgress:
				return false;
			default:
				return true;
			}
		}

		public void Send(StringView text)
		{
			mSendBuffer.Append(text);
		}

		public void SendLine(StringView text)
		{
			mSendBuffer.Append(text);
			mSendBuffer.Append('\n');
		}

		public void Flush()
		{
			while ((!mClosed) && (!mSendBuffer.IsEmpty))
			{
				switch (mSocket.Send(mSendBuffer.Ptr, mSendBuffer.Length))
				{
				case .Ok(let sent):
					if (sent <= 0)
						return;
					mSendBuffer.Remove(0, sent);
				case .Err(let err):
					if (IsClosed(err))
						mClosed = true;
					return;
				}
			}
		}

		public void Receive(List<String> outLines)
		{
			uint8[4096] buf = ?;
			RecvLoop: while (!mClosed)
			{
				switch (mSocket.Recv(&buf, buf.Count))
				{
				case .Ok(let received):
					mRecvBuffer.Append(StringView((char8*)&buf, received));
				case .Err(let err):
					if (IsClosed(err))
						mClosed = true;
					break RecvLoop;
				}
			}

			while (true)
			{
				int nl = mRecvBuffer.IndexOf('\n');
				if (nl < 0)
					break;
				let line = new String(mRecvBuffer, 0, nl);
				if (line.EndsWith('\r'))
					line.RemoveToEnd(line.Length - 1);
				mRecvBuffer.Remove(0, nl + 1);
				outLines.Add(line);
			}
		}
	}
}
