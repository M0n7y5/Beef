using System;
using System.IO;
using System.Net;
using System.Threading;
using System.Diagnostics;
using System.Collections;
using IDE;

namespace BeefHelper
{
	class Program
	{
		static void PrintHelp()
		{
			Console.WriteLine(
				"""
				BeefHelper [args]
				  Serves builds of one workspace, configuration and platform over a Unix domain socket until it is told to
				  quit, sits idle for the idle time, or passes the memory ceiling after a build. See BeefHelper/README.md.
				    -workspace=<path>       Sets the workspace path (defaults to the current directory)
				    -config=<config>        Sets the config (defaults to Debug)
				    -platform=<platform>    Sets the platform (defaults to the system platform)
				    -idle=<seconds>         Ends after this long without a request (defaults to 1800)
				    -maxmem=<megabytes>     Ends after a build that leaves it above this resident size (defaults to 8192)
				    -socket=<path>          Listens on this path in place of the one named from the workspace
				    -socketpath             Prints the socket path for the other arguments and exits
				    -version                Prints the version and protocol and exits

				BeefHelper -connect [-workspace=<path>] [-config=<config>] [-platform=<platform>] [-socket=<path>] [-wait=<seconds>] <request>...
				  Sends each request (build, cancel, status, quit) to a running helper and prints its replies. The exit code is
				  the last build's, 2 when no helper answers within the wait (defaults to 0 seconds), 4 when the helper ended.
				""");
		}

		static void GetSocketPath(String[] args, String outPath)
		{
			String workspace = scope .();
			String config = scope .("Debug");
			String platform = scope .(IDEApp.sPlatform64Name);
			for (let arg in args)
			{
				int eq = arg.IndexOf('=');
				if (eq < 0)
					continue;
				let key = StringView(arg, 0, eq);
				let value = StringView(arg, eq + 1);
				if ((key == "-workspace") || (key == "-proddir"))
					HelperSocket.NormalizeWorkspace(value, workspace..Clear());
				else if (key == "-config")
					config.Set(value);
				else if (key == "-platform")
					platform.Set(value);
				else if (key == "-socket")
				{
					outPath.Set(value);
					return;
				}
			}
			if (workspace.IsEmpty)
				HelperSocket.NormalizeWorkspace(Directory.GetCurrentDirectory(.. scope .()), workspace);
			HelperSocket.GetPath(workspace, config, platform, outPath);
		}

		static int32 RunClient(String[] args)
		{
			let path = GetSocketPath(args, .. scope .());
			double waitSeconds = 0;
			let requests = scope List<StringView>();
			for (let arg in args)
			{
				if (arg.StartsWith("-wait="))
					waitSeconds = double.Parse(StringView(arg, 6)).GetValueOrDefault();
				else if (!arg.StartsWith("-"))
					requests.Add(arg);
			}

			Socket socket = null;
			let watch = scope Stopwatch(true);
			while (true)
			{
				if (HelperSocket.Connect(path) case .Ok(let connected))
				{
					socket = connected;
					break;
				}
				if (watch.Elapsed.TotalSeconds >= waitSeconds)
				{
					Console.Error.WriteLine("BeefHelper: no helper answers on {}", path);
					return 2;
				}
				Thread.Sleep(100);
			}
			defer delete socket;

			String pending = scope .();
			bool ended = false;
			bool ReadLine(String outLine)
			{
				while (true)
				{
					int nl = pending.IndexOf('\n');
					if (nl >= 0)
					{
						outLine.Set(StringView(pending, 0, nl));
						pending.Remove(0, nl + 1);
						return true;
					}
					uint8[4096] buf = ?;
					switch (socket.Recv(&buf, buf.Count))
					{
					case .Ok(let received):
						pending.Append(StringView((char8*)&buf, received));
					case .Err:
						return false;
					}
				}
			}

			let line = scope String();
			if (!ReadLine(line))
				return 4;
			Console.WriteLine(line);

			int32 result = 0;
			for (let request in requests)
			{
				let text = scope String()..AppendF("{}\n", request);
				if (socket.Send(text.Ptr, text.Length) case .Err)
				{
					// The helper ended before this request: what it sent last says why
					while (ReadLine(line))
						Console.WriteLine(line);
					return 4;
				}
				StringView done = "@@ error";
				if (request == "build")
					done = "@@ end ";
				else if (request == "status")
					done = "@@ status";
				else if (request == "cancel")
					done = "@@ cancel";
				else if (request == "quit")
					done = "@@ bye";
				while (true)
				{
					if (!ReadLine(line))
						return 4;
					Console.WriteLine(line);
					if (line.StartsWith("@@ end "))
					{
						let exitAt = line.IndexOf("exit=");
						result = (line[exitAt + 5] == '0') ? 0 : 1;
					}
					if (line.StartsWith("@@ bye"))
					{
						ended = true;
						break;
					}
					if ((line.StartsWith(done)) || (line.StartsWith("@@ error")))
						break;
				}
				if (ended)
					return (request == "quit") ? result : 4;
			}
			return result;
		}

		public static int32 Main(String[] args)
		{
			for (let arg in args)
			{
				if (arg == "-help")
				{
					PrintHelp();
					return 0;
				}
				if (arg == "-connect")
					return RunClient(args);
				if (arg == "-socketpath")
				{
					Console.WriteLine(GetSocketPath(args, .. scope .()));
					return 0;
				}
			}

			HelperApp app = new HelperApp();
			app.ParseCommandLine(args);
			if (app.mVerb == .GetVersion)
			{
				Console.WriteLine("BeefHelper {} protocol {}", IDEApp.cVersion, HelperSocket.cProtocolVersion);
			}
			else if (!app.mFailed)
			{
				app.Init();
				if (!app.mFailed)
					app.Run();
			}
			app.Shutdown();
			int32 result = app.mEnded ? 0 : ((app.mExitCode != 0) ? app.mExitCode : (app.mFailed ? 1 : 0));
			delete app;
			return result;
		}
	}
}
