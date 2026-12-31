using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using OpenTK;
using Point = System.Drawing.Point;
using Rectangle = System.Drawing.Rectangle;

namespace OpenBve
{
	/// <summary>
	/// Runs the Unreal renderer and the host behind the OpenBVE window. OpenBVE keeps its menus,
	/// HUD and controls and draws them over Unreal's picture, leaving the rest transparent.
	/// Does nothing unless an Unreal build is found in the "Unreal" folder next to OpenBVE.
	/// </summary>
	internal static class ExternalRenderer
	{
		private static Process host;
		private static Process unreal;
		private static IntPtr job;
		private static IntPtr unrealWindow;
		private static bool transparent;
		private static bool minimised;
		private static Rectangle placed;
		private static int framesSincePlaced;

		/// <summary>True once Unreal's window is on screen; the 3D view is then not drawn.</summary>
		internal static bool Active { get; private set; }

		/// <summary>True if the Unreal game was started.</summary>
		internal static bool Launched => unreal != null;

		private static bool reportedExit;

		internal static void Start()
		{
			if (Environment.OSVersion.Platform != PlatformID.Win32NT ||
				Environment.GetEnvironmentVariable("OPENBVE_NO_UNREAL") == "1")
			{
				return;
			}

			try
			{
				string root = AppDomain.CurrentDomain.BaseDirectory;
				string unrealFolder = Path.Combine(root, "Unreal");
				if (!Directory.Exists(unrealFolder))
				{
					return;
				}

				// The game itself, not the launcher stub or the engine's helper programs.
				string game = Directory.GetFiles(unrealFolder, "*.exe", SearchOption.AllDirectories)
					.FirstOrDefault(p => p.Contains(@"\Binaries\Win64\") && !p.Contains(@"\Engine\"));
				string hostExe = Path.Combine(root, "Host", "OpenBVESimulationHost.exe");
				if (game == null || !File.Exists(hostExe))
				{
					Program.FileSystem.AppendToLogFile("External renderer: Unreal game or host not found.");
					return;
				}

				CreateKillOnCloseJob();
				host = Launch(hostExe, "");
				unreal = Launch(game, "-windowed -ResX=1280 -ResY=720 -nosplash");
				Program.FileSystem.AppendToLogFile("External renderer started.");
			}
			catch (Exception ex)
			{
				Program.FileSystem.AppendToLogFile("External renderer failed to start: " + ex.Message);
				Stop();
			}
		}

		private static Process Launch(string path, string arguments)
		{
			Process process = Process.Start(new ProcessStartInfo(path, arguments)
			{
				UseShellExecute = false,
				CreateNoWindow = true,
				WorkingDirectory = Path.GetDirectoryName(path)
			});
			if (process != null && job != IntPtr.Zero)
			{
				AssignProcessToJobObject(job, process.Handle);
			}
			return process;
		}

		/// <summary>Keeps Unreal directly behind the OpenBVE window. Call once per frame.</summary>
		internal static void Update(GameWindow window, bool ready)
		{
			if (unreal == null)
			{
				return;
			}

			if (unreal.HasExited)
			{
				Active = false;
				if (!reportedExit)
				{
					reportedExit = true;
					Program.FileSystem.AppendToLogFile("External renderer: Unreal has closed.");
					// OpenBVE is headless, so it has no picture of its own to fall back to.
					System.Windows.Forms.MessageBox.Show(
						"The Unreal renderer has closed. Please restart OpenBVE.", "OpenBVE");
				}
				return;
			}

			IntPtr own = window.WindowInfo.Handle;
			if (unrealWindow == IntPtr.Zero)
			{
				unreal.Refresh();
				unrealWindow = unreal.MainWindowHandle;
				if (unrealWindow == IntPtr.Zero)
				{
					return;
				}

				// No border, no taskbar button and never takes the keyboard.
				SetWindowLong(unrealWindow, GwlStyle, unchecked((int)(WsPopup | WsVisible)));
				SetWindowLong(unrealWindow, GwlExStyle, WsExToolWindow | WsExNoActivate);
				SetForegroundWindow(own);
			}

			// Until the route has loaded, the menu and loading screen stay opaque.
			if (!ready)
			{
				return;
			}

			bool isMinimised = window.WindowState == WindowState.Minimized;
			if (isMinimised)
			{
				if (!minimised)
				{
					ShowWindow(unrealWindow, SwHide);
					minimised = true;
				}
				return;
			}

			GetClientRect(own, out Rect client);
			Point origin = new Point(0, 0);
			ClientToScreen(own, ref origin);
			Rectangle target = new Rectangle(origin.X, origin.Y, client.Right, client.Bottom);

			// Also re-assert the order now and then, e.g. after switching programs.
			if (minimised || target != placed || ++framesSincePlaced >= 30)
			{
				SetWindowPos(unrealWindow, own, target.X, target.Y, target.Width, target.Height,
					SwpNoActivate | SwpShowWindow | SwpFrameChanged);
				placed = target;
				framesSincePlaced = 0;
				minimised = false;
			}

			if (!transparent)
			{
				// Let the window manager use the alpha channel of OpenBVE's frames.
				IntPtr region = CreateRectRgn(0, 0, -1, -1);
				BlurBehind blur = new BlurBehind { Flags = 3, Enable = true, Region = region };
				transparent = DwmEnableBlurBehindWindow(own, ref blur) == 0;
				DeleteObject(region);
			}

			Active = transparent;
		}

		internal static void Stop()
		{
			Active = false;
			foreach (Process process in new[] { unreal, host })
			{
				try
				{
					if (process != null && !process.HasExited)
					{
						process.Kill();
					}
				}
				catch (Exception)
				{
					// Already closing.
				}
			}
			unreal = null;
			host = null;
		}

		// Windows then ends the children even if OpenBVE crashes.
		private static void CreateKillOnCloseJob()
		{
			job = CreateJobObject(IntPtr.Zero, null);
			ExtendedLimits limits = new ExtendedLimits();
			limits.Basic.LimitFlags = 0x2000; // JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
			SetInformationJobObject(job, 9, ref limits, Marshal.SizeOf(typeof(ExtendedLimits)));
		}

		private const int GwlStyle = -16;
		private const int GwlExStyle = -20;
		private const uint WsPopup = 0x80000000;
		private const uint WsVisible = 0x10000000;
		private const int WsExToolWindow = 0x80;
		private const int WsExNoActivate = 0x08000000;
		private const int SwHide = 0;
		private const uint SwpNoActivate = 0x10;
		private const uint SwpShowWindow = 0x40;
		private const uint SwpFrameChanged = 0x20;

		[StructLayout(LayoutKind.Sequential)]
		private struct Rect { public int Left, Top, Right, Bottom; }

		[StructLayout(LayoutKind.Sequential)]
		private struct BlurBehind
		{
			public int Flags;
			[MarshalAs(UnmanagedType.Bool)] public bool Enable;
			public IntPtr Region;
			[MarshalAs(UnmanagedType.Bool)] public bool TransitionOnMaximized;
		}

		[StructLayout(LayoutKind.Sequential)]
		private struct BasicLimits
		{
			public long PerProcessUserTimeLimit, PerJobUserTimeLimit;
			public uint LimitFlags;
			public UIntPtr MinimumWorkingSetSize, MaximumWorkingSetSize;
			public uint ActiveProcessLimit;
			public UIntPtr Affinity;
			public uint PriorityClass, SchedulingClass;
		}

		[StructLayout(LayoutKind.Sequential)]
		private struct IoCounters
		{
			public ulong ReadOperations, WriteOperations, OtherOperations, ReadBytes, WriteBytes, OtherBytes;
		}

		[StructLayout(LayoutKind.Sequential)]
		private struct ExtendedLimits
		{
			public BasicLimits Basic;
			public IoCounters Io;
			public UIntPtr ProcessMemoryLimit, JobMemoryLimit, PeakProcessMemoryUsed, PeakJobMemoryUsed;
		}

		[DllImport("user32.dll")] private static extern int SetWindowLong(IntPtr window, int index, int value);
		[DllImport("user32.dll")] private static extern bool SetWindowPos(IntPtr window, IntPtr after, int x, int y, int width, int height, uint flags);
		[DllImport("user32.dll")] private static extern bool GetClientRect(IntPtr window, out Rect rect);
		[DllImport("user32.dll")] private static extern bool ClientToScreen(IntPtr window, ref Point point);
		[DllImport("user32.dll")] private static extern bool ShowWindow(IntPtr window, int command);
		[DllImport("user32.dll")] private static extern bool SetForegroundWindow(IntPtr window);
		[DllImport("dwmapi.dll")] private static extern int DwmEnableBlurBehindWindow(IntPtr window, ref BlurBehind blur);
		[DllImport("gdi32.dll")] private static extern IntPtr CreateRectRgn(int left, int top, int right, int bottom);
		[DllImport("gdi32.dll")] private static extern bool DeleteObject(IntPtr handle);
		[DllImport("kernel32.dll", CharSet = CharSet.Unicode)] private static extern IntPtr CreateJobObject(IntPtr attributes, string name);
		[DllImport("kernel32.dll")] private static extern bool SetInformationJobObject(IntPtr job, int infoClass, ref ExtendedLimits info, int length);
		[DllImport("kernel32.dll")] private static extern bool AssignProcessToJobObject(IntPtr job, IntPtr process);
	}
}
