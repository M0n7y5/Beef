using System;
using System.IO;
using System.Net;
using System.Threading;
using System.Diagnostics;
using System.Collections;
using Beefy.utils;
using IDE;
using IDE.Compiler;
using BeefBuild;

namespace BeefHelper
{
	// Stays up for one workspace, configuration and platform so each build starts from the last one's compiler state (protocol in README.md)
	class HelperApp : BuildApp
	{
		const int32 SIGHUP = 1;
		const int32 SIGINT = 2;
		const int32 SIGPIPE = 13;
		const int32 SIGTERM = 15;

		[CLink]
		static extern void* signal(int32 sig, void* handler);

		static volatile int32 sSignal;
		static Monitor sOutputMonitor = new .() ~ delete _;
		static HelperApp sServer;
		static function void(StringView str) sConsoleOut;

		public int32 mIdleSeconds = 30 * 60;
		public int64 mMaxMemoryMB = 8 * 1024;
		public String mSocketPath = new .() ~ delete _;
		public int32 mExitCode;
		public bool mEnded;

		Socket mListenSocket ~ delete _;
		List<HelperConn> mConns = new .() ~ DeleteContainerAndItems!(_);
		List<(HelperConn conn, String request)> mRequests = new .() ~
			{
				for (var request in _)
					delete request.request;
				delete _;
			};
		String mVersionLine = new .() ~ delete _;
		int mNextConnId = 1;
		bool mServing;
		bool mBuilding;
		bool mCancelSent;
		HelperConn mBuildConn;
		String mBuildOutput = new .() ~ delete _;
		int mHoldFrom = -1;
		String mTypeDefList = new .() ~ delete _;
		Stopwatch mBuildWatch = new .() ~ delete _;
		Stopwatch mIdleWatch = new .() ~ delete _;
		int mBuildCount;
		String mEndReason ~ delete _;

		Dictionary<String, DateTime> mSourceTimes = new .() ~ DeleteDictionaryAndKeys!(_);
		Dictionary<String, String> mDeclarations = new .() ~ DeleteDictionaryAndKeysAndValues!(_);
		Dictionary<String, DateTime> mProjectFileTimes = new .() ~ DeleteDictionaryAndKeys!(_);

		public override bool HandleCommandLineParam(String key, String value)
		{
			if (value != null)
			{
				switch (key)
				{
				case "-idle":
					if (int32.Parse(value) case .Ok(let seconds))
					{
						mIdleSeconds = seconds;
						return true;
					}
					return false;
				case "-maxmem":
					if (int64.Parse(value) case .Ok(let megabytes))
					{
						mMaxMemoryMB = megabytes;
						return true;
					}
					return false;
				case "-socket":
					mSocketPath.Set(value);
					return true;
				}
			}
			return base.HandleCommandLineParam(key, value);
		}

		public override void Init()
		{
			// CLI builds never create the resolve compiler, but a Beef clean recreates it unless this is set
			mNoResolve = true;
			base.Init();
			// BuildApp's progress bar goes to the console, which the helper captures for its clients
			this.[Friend]mProgressIdx = int.MaxValue;
			if (mFailed)
				return;

			if ((mVerb != .None) || (mIsTest) || (mWantsGenerate) || (mTargetProject != null))
			{
				Fail("BeefHelper builds the whole workspace only: -run, -test, -new, -generate and -project are not supported");
				return;
			}

			let workspaceDir = HelperSocket.NormalizeWorkspace(mWorkspace.mDir, .. scope .());
			if (mSocketPath.IsEmpty)
				HelperSocket.GetPath(workspaceDir, mConfigName, mPlatformName, mSocketPath);

			switch (HelperSocket.Listen(mSocketPath))
			{
			case .Ok(let socket):
				mListenSocket = socket;
			case .Err(let err):
				switch (err)
				{
				case .AlreadyRunning:
					Console.Error.WriteLine("BeefHelper: another helper serves {}", mSocketPath);
					mExitCode = 3;
				case .PathTooLong:
					Console.Error.WriteLine("BeefHelper: the socket path is too long: {}", mSocketPath);
					mExitCode = 1;
				case .NoDirectory:
					Console.Error.WriteLine("BeefHelper: cannot create the socket's folder for {}", mSocketPath);
					mExitCode = 1;
				case .BindFailed:
					Console.Error.WriteLine("BeefHelper: cannot listen on {}", mSocketPath);
					mExitCode = 1;
				}
				mFailed = true;
				return;
			}

			let exePath = Environment.GetExecutableFilePath(.. scope .());
			let built = File.GetLastWriteTimeUtc(exePath).GetValueOrDefault();
			let unixSeconds = (int64)(built - DateTime(1970, 1, 1)).TotalSeconds;
			mVersionLine.AppendF("@@ beefhelper protocol={} version={} built={} pid={} config={} platform={} workspace={}",
				HelperSocket.cProtocolVersion, cVersion, unixSeconds, Process.CurrentId, mConfigName, mPlatformName, workspaceDir);

			ScanSources(true, scope .());
			RecordProjectFiles();

			function void(int32) handler = => OnSignal;
			signal(SIGTERM, (void*)handler);
			signal(SIGINT, (void*)handler);
			signal(SIGHUP, (void*)(int)1);
			signal(SIGPIPE, (void*)(int)1);

			Console.WriteLine("BeefHelper ready {}", mSocketPath);
			Console.Out.Flush();
			sServer = this;
			sConsoleOut = Console.[Friend]OutString;
			Console.[Friend]sOutString = => CaptureOutput;
			mServing = true;
			mIdleWatch.Start();
		}

		protected override void BeefCompileStarted()
		{
		}

		protected override void BeefCompileDone()
		{
		}

		[CallingConvention(.Cdecl)]
		static void OnSignal(int32 sig)
		{
			sSignal = sig;
		}

		static void CaptureOutput(StringView str)
		{
			using (sOutputMonitor.Enter())
			{
				let server = sServer;
				if ((server == null) || (!server.mBuilding))
					return;
				server.mBuildOutput.Append(str);
				if ((server.mBuildConn != null) && (server.mHoldFrom < 0))
					server.mBuildConn.Send(str);
			}
		}

		protected override void MarkCompilerOutput(int32 markId)
		{
			using (sOutputMonitor.Enter())
			{
				if ((mBuilding) && (mHoldFrom < 0))
					mHoldFrom = mBuildOutput.Length;
			}
		}

		protected override void UndoCompilerOutput(int32 markId)
		{
			using (sOutputMonitor.Enter())
			{
				if (mHoldFrom >= 0)
					mBuildOutput.RemoveToEnd(mHoldFrom);
			}
		}

		static int64 GetResidentKB()
		{
			let text = scope String();
			if (File.ReadAllText("/proc/self/status", text) case .Err)
				return 0;
			for (let line in text.Split('\n'))
			{
				if (!line.StartsWith("VmRSS:"))
					continue;
				var value = StringView(line, 6);
				value.Trim();
				if (value.EndsWith(" kB"))
					value.RemoveFromEnd(3);
				return int64.Parse(value).GetValueOrDefault();
			}
			return 0;
		}

		void Reply(HelperConn conn, StringView text)
		{
			using (sOutputMonitor.Enter())
				conn.SendLine(text);
		}

		void Accept()
		{
			while (true)
			{
				let socket = new Socket();
				if (socket.AcceptFrom(mListenSocket) case .Err)
				{
					delete socket;
					break;
				}
				let conn = new HelperConn();
				conn.mSocket = socket;
				conn.mId = mNextConnId++;
				Reply(conn, mVersionLine);
				mConns.Add(conn);
			}
		}

		void ReadRequests()
		{
			let lines = scope List<String>();
			for (let conn in mConns)
			{
				conn.Receive(lines);
				for (let line in lines)
				{
					line.Trim();
					if (line.IsEmpty)
					{
						delete line;
					}
					else if (line == "status")
					{
						let state = mBuilding ? "building" : "idle";
						Reply(conn, scope $"@@ status state={state} queued={mRequests.Count} builds={mBuildCount} clients={mConns.Count} rss={GetResidentKB()} idle={(int)mIdleWatch.Elapsed.TotalSeconds}");
						delete line;
					}
					else if (line == "cancel")
					{
						if ((mBuilding) && (IsCompiling))
						{
							this.[Friend]CancelBuild();
							Reply(conn, "@@ cancel sent");
						}
						else
							Reply(conn, "@@ cancel idle");
						delete line;
					}
					else
						mRequests.Add((conn, line));
				}
				lines.Clear();
			}

			for (int i = mConns.Count - 1; i >= 0; i--)
			{
				let conn = mConns[i];
				if (!conn.mClosed)
					continue;
				// A client that goes away mid-build leaves the build running: its result is the compiler state the next build starts from
				using (sOutputMonitor.Enter())
				{
					if (mBuildConn == conn)
						mBuildConn = null;
				}
				for (int r = mRequests.Count - 1; r >= 0; r--)
				{
					if (mRequests[r].conn == conn)
					{
						delete mRequests[r].request;
						mRequests.RemoveAt(r);
					}
				}
				mConns.RemoveAt(i);
				delete conn;
			}
		}

		void Flush()
		{
			using (sOutputMonitor.Enter())
			{
				for (let conn in mConns)
					conn.Flush();
			}
		}

		void RunRequest(HelperConn conn, String request)
		{
			mIdleWatch.Restart();
			let verb = StringView(request, 0, Math.Max(request.IndexOf(' '), 0));
			if (request == "build")
				StartBuild(conn);
			else if (request == "quit")
				End("quit");
			else if ((request == "open") || (request == "complete") || (request == "goto") || (request == "classify") ||
				(verb == "open") || (verb == "complete") || (verb == "goto") || (verb == "classify"))
				Reply(conn, scope $"@@ error unsupported {request}");
			else
				Reply(conn, scope $"@@ error unknown {request}");
		}

		void StartBuild(HelperConn conn)
		{
			let changed = scope String();
			if (ProjectFilesChanged(changed))
			{
				End(scope $"restart {changed} changed");
				return;
			}

			if (FindAddedOrRemoved(changed..Clear()))
			{
				End(scope $"restart {changed}");
				return;
			}

			ScanSources(false, changed..Clear());
			if (!changed.IsEmpty)
			{
				End(scope $"restart {changed} declarations changed");
				return;
			}
			mFailed = false;
			mLastCompileFailed = false;
			mCancelSent = false;
			using (sOutputMonitor.Enter())
			{
				mBuildOutput.Clear();
				mBuildConn = conn;
				mBuilding = true;
			}
			mBuildWatch.Restart();
			if (!Compile(.Normal, null))
				mFailed = true;
		}

		static int CountAfter(StringView line, StringView label)
		{
			int start = line.IndexOf(label);
			if (start < 0)
				return 0;
			start += label.Length;
			int end = start;
			while ((end < line.Length) && (line[end].IsDigit))
				end++;
			return int.Parse(StringView(line, start, end - start)).GetValueOrDefault();
		}

		void CountMessages(out int errors, out int warnings)
		{
			errors = 0;
			warnings = 0;
			int errorLines = 0;
			int warningLines = 0;
			bool hadSummary = false;
			for (let line in mBuildOutput.Split('\n'))
			{
				if (line.StartsWith("ERROR:"))
					errorLines++;
				else if (line.StartsWith("WARNING"))
					warningLines++;
				else if (line.StartsWith("Errors: "))
				{
					hadSummary = true;
					errors = CountAfter(line, "Errors: ");
					warnings = CountAfter(line, "Warnings: ");
				}
			}
			if (!hadSummary)
			{
				errors = errorLines;
				warnings = warningLines;
			}
		}

		// After a type declaration came or went an incremental compile can keep generic code sized by comptime for the old declarations
		bool TypeDeclarationsChanged()
		{
			let typeDefList = scope String();
			mBfBuildSystem.Lock(0);
			mBfBuildCompiler.GetTypeDefList(typeDefList);
			mBfBuildSystem.Unlock();
			bool changed = (!mTypeDefList.IsEmpty) && (typeDefList != mTypeDefList);
			mTypeDefList.Set(typeDefList);
			return changed;
		}

		void FinishBuild()
		{
			CountMessages(let errors, let warnings);
			int exitCode = ((mFailed) || (mLastCompileFailed) || (errors > 0)) ? 1 : 0;
			bool untrusted = TypeDeclarationsChanged();
			using (sOutputMonitor.Enter())
			{
				if (mHoldFrom >= 0)
				{
					mBuildConn?.Send(StringView(mBuildOutput, mHoldFrom));
					mHoldFrom = -1;
				}
				mBuilding = false;
				if ((!untrusted) || (exitCode != 0))
					mBuildConn?.SendLine(scope $"@@ end exit={exitCode} errors={errors} warnings={warnings} ms={mBuildWatch.ElapsedMilliseconds}");
				mBuildConn = null;
			}
			mBuildCount++;
			mIdleWatch.Restart();
			if (untrusted)
				End("restart type declarations changed");
			else if ((mEndReason == null) && (GetResidentKB() > mMaxMemoryMB * 1024))
				End("memory");
		}

		void End(StringView reason)
		{
			if (mEndReason == null)
				mEndReason = new String(reason);
		}

		void Finish()
		{
			using (sOutputMonitor.Enter())
			{
				for (let conn in mConns)
				{
					conn.SendLine(scope $"@@ bye {mEndReason}");
					conn.Flush();
				}
			}
			mListenSocket.Close();
			HelperSocket.RemoveSocket(mSocketPath);
			sConsoleOut(scope $"BeefHelper ended: {mEndReason}\n");
			mServing = false;
			mEnded = true;
			mExitCode = 0;
			Stop();
		}

		protected override bool UpdateLoaded()
		{
			if (!mServing)
				return true;

			if (sSignal != 0)
			{
				End((sSignal == SIGINT) ? "interrupt" : "terminate");
				sSignal = 0;
			}

			Accept();
			ReadRequests();

			if (mBuilding)
			{
				if ((mEndReason != null) && (!mCancelSent) && (IsCompiling))
				{
					mCancelSent = true;
					this.[Friend]CancelBuild();
				}
				if (!IsCompiling)
					FinishBuild();
			}
			else if (mEndReason == null)
			{
				if (!mRequests.IsEmpty)
				{
					let request = mRequests.PopFront();
					RunRequest(request.conn, request.request);
					delete request.request;
				}
				else if (mIdleWatch.Elapsed.TotalSeconds >= mIdleSeconds)
					End("idle");
			}

			Flush();
			if ((mEndReason != null) && (!mBuilding))
				Finish();
			return true;
		}

		void RecordProjectFiles()
		{
			let paths = scope List<String>();
			defer ClearAndDeleteItems(paths);
			GetProjectFiles(paths);
			for (let path in paths)
				mProjectFileTimes[new .(path)] = File.GetLastWriteTime(path).GetValueOrDefault();
		}

		void GetProjectFiles(List<String> outPaths)
		{
			outPaths.Add(new $"{mWorkspace.mDir}/BeefSpace.toml");
			for (let project in mWorkspace.mProjects)
			{
				if (!project.mProjectPath.IsEmpty)
					outPaths.Add(new .(project.mProjectPath));
			}
		}

		bool ProjectFilesChanged(String outName)
		{
			let paths = scope List<String>();
			defer ClearAndDeleteItems(paths);
			GetProjectFiles(paths);
			for (let path in paths)
			{
				let time = File.GetLastWriteTime(path).GetValueOrDefault();
				if ((!mProjectFileTimes.TryGetValue(path, let prevTime)) || (prevTime != time))
				{
					outName.Set(path);
					return true;
				}
			}
			return false;
		}

		// The IDE learns of changed, created and deleted files from its file watcher, which CLI builds do not run
		bool FindAddedOrRemoved(String outWhat)
		{
			let known = scope HashSet<String>();
			defer { for (let path in known) delete path; }
			for (let project in mWorkspace.mProjects)
			{
				bool removed = false;
				project.WithProjectItems(scope [&] (item) =>
					{
						if (let source = item as ProjectSource)
						{
							let path = source.GetFullImportPath(.. new .());
							if ((!removed) && (IsBeefFile(path)) && (!File.Exists(path)))
							{
								outWhat.AppendF("{} removed", path);
								removed = true;
							}
							if (!known.Add(path))
								delete path;
						}
					});
				if (removed)
					return true;
			}

			for (let project in mWorkspace.mProjects)
			{
				if (!project.mRootFolder.IsAutoInclude())
					continue;
				let dir = project.mRootFolder.GetFullImportPath(.. scope .());
				if (FindAdded(dir, known, outWhat))
					return true;
			}
			return false;
		}

		bool FindAdded(StringView dir, HashSet<String> known, String outWhat)
		{
			for (let entry in Directory.Enumerate(dir))
			{
				let name = entry.GetFileName(.. scope .());
				if (IsFilteredOut(name))
					continue;
				let path = entry.GetFilePath(.. scope .());
				if (entry.IsDirectory)
				{
					if (FindAdded(path, known, outWhat))
						return true;
				}
				else if ((IsBeefFile(path)) && (!known.Contains(path)))
				{
					outWhat.AppendF("{} added", path);
					return true;
				}
			}
			return false;
		}

		void ScanSources(bool record, String outDeclarationsChanged)
		{
			for (let project in mWorkspace.mProjects)
			{
				project.WithProjectItems(scope (item) =>
					{
						if (let source = item as ProjectSource)
							ScanSource(source, record, outDeclarationsChanged);
					});
			}
		}

		// Only a change to these lines makes the incremental build untrusted (see TypeDeclarationsChanged)
		static void GetDeclarations(StringView text, String outDeclarations)
		{
			for (var line in text.Split('\n'))
			{
				line.Trim();
				if (line.StartsWith("//"))
					continue;
				bool isDeclaration = line.StartsWith('[');
				for (let word in line.Split(' ', '\t', '<', '(', ':', '{'))
				{
					if ((word == "class") || (word == "struct") || (word == "enum") || (word == "interface") ||
						(word == "extension") || (word == "typealias") || (word == "delegate") || (word == "function"))
						isDeclaration = true;
				}
				if (isDeclaration)
					outDeclarations.Append(line, "\n");
			}
		}

		void RecordDeclarations(String path, bool record, String outDeclarationsChanged)
		{
			let text = scope String();
			if (File.ReadAllText(path, text) case .Err)
				return;
			let declarations = new String();
			GetDeclarations(text, declarations);
			if (mDeclarations.TryGetValue(path, let prevDeclarations))
			{
				if ((!record) && (outDeclarationsChanged.IsEmpty) && (declarations != prevDeclarations))
					outDeclarationsChanged.Set(path);
				delete prevDeclarations;
				mDeclarations[path] = declarations;
			}
			else
				mDeclarations[new .(path)] = declarations;
		}

		void ScanSource(ProjectSource source, bool record, String outDeclarationsChanged)
		{
			let path = source.GetFullImportPath(.. scope .());
			let time = File.GetLastWriteTime(path).GetValueOrDefault();
			if (mSourceTimes.TryGetValue(path, let prevTime))
			{
				if (prevTime == time)
					return;
				mSourceTimes[path] = time;
				if (IsBeefFile(path))
					RecordDeclarations(path, record, outDeclarationsChanged);
				// The compilers would otherwise read the text cached when the file was last loaded
				if (source.mEditData != null)
				{
					using (mMonitor.Enter())
						source.mEditData.SetSavedData(null, IdSpan());
				}
				source.HasChangedSinceLastCompile = true;
			}
			else
			{
				mSourceTimes[new .(path)] = time;
				if (IsBeefFile(path))
					RecordDeclarations(path, record, outDeclarationsChanged);
			}
		}
	}
}
