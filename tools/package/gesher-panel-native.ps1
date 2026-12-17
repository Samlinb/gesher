# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Compile with the panel's existing taskbar helper, not in a second compiler call.
if (-not ('Gesher.PanelChangeMonitor' -as [type])) {
    $nativeSource = @'
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

namespace Gesher {
  public static class Win32ShellGroup {
    [DllImport("shell32.dll", CharSet=CharSet.Unicode)]
    public static extern int SetCurrentProcessExplicitAppUserModelID(string appID);
  }


  // Each card represents a real, currently visible window of this installation's
  // dalvikvm.exe. The actions recheck both PID and image path before touching a
  // handle, so an old card cannot close an unrelated Windows application.
  public sealed class PanelTask {
    public long Handle { get; set; }
    public int ProcessId { get; set; }
    public string Title { get; set; }
  }

  public static class PanelAndroidTasks {
    delegate bool EnumWindowProc(IntPtr hwnd, IntPtr param);
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumWindowProc callback, IntPtr param);
    [DllImport("user32.dll")] static extern bool IsWindow(IntPtr hwnd);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr hwnd);
    [DllImport("user32.dll")] static extern IntPtr GetWindow(IntPtr hwnd, uint command);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr hwnd, out int processId);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetWindowText(IntPtr hwnd, StringBuilder text, int count);
    [DllImport("user32.dll")] static extern int GetWindowTextLength(IntPtr hwnd);
    [DllImport("user32.dll")] static extern bool SetForegroundWindow(IntPtr hwnd);
    [DllImport("user32.dll")] static extern bool ShowWindow(IntPtr hwnd, int command);
    [DllImport("user32.dll")] static extern bool IsIconic(IntPtr hwnd);
    [DllImport("user32.dll", SetLastError=true)] static extern bool PostMessage(IntPtr hwnd, uint message, IntPtr wParam, IntPtr lParam);

    // A private runtime may run as another account. For visible top-level windows
    // ask only for the public image name, never process memory or elevated access.
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern IntPtr OpenProcess(uint desiredAccess, bool inherit, int pid);
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern bool QueryFullProcessImageName(IntPtr proc, int flags, StringBuilder fileName, ref int size);
    [DllImport("kernel32.dll")]
    static extern bool CloseHandle(IntPtr handle);
    static bool MatchesExecutable(int pid, string expectedExecutable) {
      if (pid <= 0 || String.IsNullOrWhiteSpace(expectedExecutable)) return false;
      IntPtr h = IntPtr.Zero;
      try {
        h = OpenProcess(0x1000, false, pid); // PROCESS_QUERY_LIMITED_INFORMATION
        if (h == IntPtr.Zero) return false;
        int size = 1024;
        StringBuilder filename = new StringBuilder(size);
        if (!QueryFullProcessImageName(h, 0, filename, ref size)) return false;
        return String.Equals(Path.GetFullPath(filename.ToString()),
                             Path.GetFullPath(expectedExecutable), StringComparison.OrdinalIgnoreCase);
      } catch { return false; }
      finally { if (h != IntPtr.Zero) CloseHandle(h); }
    }

    static bool StillOwned(PanelTask task, string executable) {
      if (task == null || task.Handle == 0 || task.ProcessId <= 0) return false;
      IntPtr hwnd = new IntPtr(task.Handle);
      if (!IsWindow(hwnd) || !IsWindowVisible(hwnd) || GetWindow(hwnd, 4) != IntPtr.Zero) return false;
      int pid;
      GetWindowThreadProcessId(hwnd, out pid);
      return pid == task.ProcessId && MatchesExecutable(pid, executable);
    }

    public static PanelTask[] ListWindows(string executable) {
      List<PanelTask> windows = new List<PanelTask>();
      Dictionary<int, bool> allowed = new Dictionary<int, bool>();
      if (String.IsNullOrWhiteSpace(executable) || !File.Exists(executable)) return windows.ToArray();
      EnumWindows(delegate(IntPtr hwnd, IntPtr unused) {
        if (!IsWindowVisible(hwnd) || GetWindow(hwnd, 4) != IntPtr.Zero) return true; // GW_OWNER
        int count = GetWindowTextLength(hwnd);
        if (count < 1) return true;
        int pid;
        GetWindowThreadProcessId(hwnd, out pid);
        if (pid <= 0) return true;
        bool valid;
        if (!allowed.TryGetValue(pid, out valid)) {
          valid = MatchesExecutable(pid, executable);
          allowed[pid] = valid;
        }
        if (!valid) return true;
        StringBuilder title = new StringBuilder(Math.Min(count + 1, 512));
        GetWindowText(hwnd, title, title.Capacity);
        if (title.Length == 0) return true;
        windows.Add(new PanelTask { Handle = hwnd.ToInt64(), ProcessId = pid, Title = title.ToString() });
        return true;
      }, IntPtr.Zero);
      return windows.ToArray();
    }

    public static bool ActivateWindow(PanelTask task, string executable) {
      if (!StillOwned(task, executable)) return false;
      IntPtr hwnd = new IntPtr(task.Handle);
      if (IsIconic(hwnd)) ShowWindow(hwnd, 9); // SW_RESTORE
      return SetForegroundWindow(hwnd);
    }

    public static bool CloseWindow(PanelTask task, string executable) {
      if (!StillOwned(task, executable)) return false;
      // Request a normal window close; never kill a process or force-stop a task.
      return PostMessage(new IntPtr(task.Handle), 0x0010, IntPtr.Zero, IntPtr.Zero); // WM_CLOSE
    }
  }

  // Native/.NET notification callbacks only mark state and post a managed delegate.
  // PowerShell subscribers run on the supplied WPF DispatcherSynchronizationContext.
  public sealed class PanelChangeMonitor : IDisposable {
    public const int MaximumWatchers = 8;
    readonly object gate = new object();
    readonly SynchronizationContext context;
    readonly int ownerThread;
    readonly List<FileSystemWatcher> watchers = new List<FileSystemWatcher>();
    HashSet<string> files = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
    HashSet<string> directories = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
    HashSet<string> configured = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
    string root = "";
    bool disposed, queued, faulted;
    long generation;
    Process process;
    public event EventHandler Changed;

    public PanelChangeMonitor(SynchronizationContext dispatcherContext) {
      if (dispatcherContext == null || dispatcherContext.GetType() == typeof(SynchronizationContext))
        throw new ArgumentException("A dispatcher synchronization context is required");
      context = dispatcherContext;
      ownerThread = Thread.CurrentThread.ManagedThreadId;
    }
    public long Generation { get { return Interlocked.Read(ref generation); } }
    public bool Healthy { get { lock (gate) { return !disposed && !faulted; } } }
    public int WatcherCount { get { RequireOwner(); return watchers.Count; } }
    public int ProcessCount { get { RequireOwner(); return process == null ? 0 : 1; } }
    void RequireOwner() {
      if (Thread.CurrentThread.ManagedThreadId != ownerThread)
        throw new InvalidOperationException("Panel monitor ownership crossed the dispatcher thread");
    }
    static string Full(string path) {
      string value = Path.GetFullPath(path);
      string pathRoot = Path.GetPathRoot(value);
      return value.Length > pathRoot.Length ? value.TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar) : value;
    }
    static bool Within(string path, string parent) {
      string prefix = parent.EndsWith(Path.DirectorySeparatorChar.ToString(), StringComparison.Ordinal)
          ? parent : parent + Path.DirectorySeparatorChar;
      return String.Equals(path, parent, StringComparison.OrdinalIgnoreCase) ||
          path.StartsWith(prefix, StringComparison.OrdinalIgnoreCase);
    }
    static string ExistingDirectory(string path) {
      while (!String.IsNullOrEmpty(path) && !Directory.Exists(path)) path = Path.GetDirectoryName(path);
      return path;
    }
    void Signal() {
      lock (gate) {
        if (disposed) return;
        Interlocked.Increment(ref generation);
        if (queued) return;
        queued = true;
      }
      try { context.Post(delegate(object unused) { Deliver(); }, null); }
      catch { lock (gate) { queued = false; faulted = true; } }
    }
    void Deliver() {
      EventHandler handler;
      lock (gate) {
        queued = false;
        if (disposed) return;
        // Never invoke a PowerShell delegate on a pool thread, even if a caller
        // supplies a broken synchronization context. Visible recovery still runs.
        if (Thread.CurrentThread.ManagedThreadId != ownerThread) { faulted = true; return; }
        handler = Changed;
      }
      if (handler != null) handler(this, EventArgs.Empty);
    }
    bool Relevant(string path) {
      lock (gate) {
        if (disposed) return false;
        if (files.Contains(path) || directories.Contains(path)) return true;
        // Install writes the new app's shortcut after packages.list, possibly
        // before the UI has discovered that app and added its exact icon paths.
        string apps = Path.Combine(root, "data", "data");
        if (!Within(path, apps)) return false;
        string parent = Path.GetDirectoryName(path);
        string name = Path.GetFileName(path);
        return String.Equals(Path.GetFileName(parent), "gesher-shell", StringComparison.OrdinalIgnoreCase) &&
            (String.Equals(name, "shortcut.properties", StringComparison.OrdinalIgnoreCase) ||
             String.Equals(name, "icon.ico", StringComparison.OrdinalIgnoreCase));
      }
    }
    void OnFile(object sender, FileSystemEventArgs args) { if (Relevant(args.FullPath)) Signal(); }
    void OnRename(object sender, RenamedEventArgs args) {
      if (Relevant(args.FullPath) || Relevant(args.OldFullPath)) Signal();
    }
    void OnError(object sender, ErrorEventArgs args) {
      bool first;
      lock (gate) { first = !faulted; faulted = true; }
      if (first) Signal();
    }
    void OnExited(object sender, EventArgs args) { Signal(); }

    public void SetFiles(string dataRoot, string[] paths) {
      RequireOwner();
      lock (gate) { if (disposed) return; }
      string newRoot = Full(dataRoot);
      HashSet<string> newFiles = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
      HashSet<string> newDirectories = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
      List<KeyValuePair<string, bool>> roots = new List<KeyValuePair<string, bool>>();
      HashSet<string> keys = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
      string rootDirectory = ExistingDirectory(newRoot);
      if (!String.IsNullOrEmpty(rootDirectory)) {
        bool recursive = String.Equals(rootDirectory, newRoot, StringComparison.OrdinalIgnoreCase);
        roots.Add(new KeyValuePair<string, bool>(rootDirectory, recursive));
        keys.Add(rootDirectory + "|" + recursive);
      }
      foreach (string path in paths) {
        if (String.IsNullOrWhiteSpace(path)) continue;
        string full;
        try { full = Full(path); } catch { continue; }
        newFiles.Add(full);
        string parent = Path.GetDirectoryName(full);
        for (string at = parent; !String.IsNullOrEmpty(at); at = Path.GetDirectoryName(at))
          newDirectories.Add(at);
        if (Within(full, newRoot) || roots.Count >= MaximumWatchers) continue;
        string directory = ExistingDirectory(parent);
        if (!String.IsNullOrEmpty(directory) && keys.Add(directory + "|False"))
          roots.Add(new KeyValuePair<string, bool>(directory, false));
      }
      for (string at = newRoot; !String.IsNullOrEmpty(at); at = Path.GetDirectoryName(at))
        newDirectories.Add(at);
      bool rebuild;
      lock (gate) {
        root = newRoot; files = newFiles; directories = newDirectories;
        rebuild = faulted || !configured.SetEquals(keys);
        if (rebuild) faulted = false;
      }
      if (!rebuild) return;
      CloseWatchers();
      bool healthy = true;
      foreach (KeyValuePair<string, bool> entry in roots) {
        FileSystemWatcher watcher = null;
        try {
          watcher = new FileSystemWatcher(entry.Key);
          watcher.IncludeSubdirectories = entry.Value;
          watcher.NotifyFilter = NotifyFilters.FileName | NotifyFilters.DirectoryName | NotifyFilters.LastWrite | NotifyFilters.Size;
          watcher.InternalBufferSize = 8192;
          watcher.Changed += OnFile; watcher.Created += OnFile; watcher.Deleted += OnFile;
          watcher.Renamed += OnRename; watcher.Error += OnError;
          watcher.EnableRaisingEvents = true;
          watchers.Add(watcher);
        } catch { healthy = false; if (watcher != null) watcher.Dispose(); }
      }
      // An asynchronous watcher error during setup must not be overwritten by
      // the successful creation of the remaining watchers.
      lock (gate) { configured = keys; faulted = faulted || !healthy; healthy = !faulted; }
      // Replacing a watch has a gap. A follow-up UI read covers it, without
      // claiming the freshly read view already includes every intervening event.
      if (healthy) Signal();
    }

    public void SetProcess(int pid) {
      RequireOwner();
      lock (gate) { if (disposed) return; }
      try { if (process != null && process.Id == pid && !process.HasExited) return; }
      catch { }
      CloseProcess();
      if (pid <= 0) return;
      Process next = null;
      try {
        next = Process.GetProcessById(pid);
        next.Exited += OnExited;
        next.EnableRaisingEvents = true;
        bool exited = next.HasExited;
        process = next;
        next = null;
        if (exited) Signal();
      } catch { if (next != null) next.Dispose(); Signal(); }
    }
    void CloseProcess() {
      if (process == null) return;
      process.Exited -= OnExited;
      process.Dispose();
      process = null;
    }
    void CloseWatchers() {
      foreach (FileSystemWatcher watcher in watchers) watcher.Dispose();
      watchers.Clear();
    }
    public void Dispose() {
      RequireOwner();
      lock (gate) { if (disposed) return; disposed = true; Changed = null; }
      CloseWatchers();
      CloseProcess();
    }
  }

  // The PC's smart-card readers for the Control Center's NFC reader section and offer
  // (gesher-panel-nfc.ps1; docs/devices.md, "NFC reader mode"). Read-only: the readers'
  // names and, for a card already in a reader, the ATR the Smart Card service reports in
  // the reader's state (SCardGetStatusChange without waiting). Nothing connects to a
  // card, powers it or sends it anything.
  public sealed class PanelSmartCardReader {
    public string Name { get; set; }
    public byte[] Atr { get; set; }
  }

  public sealed class PanelSmartCardObservation {
    // 0, or the PC/SC error that kept the readers from being listed.
    public int Status { get; set; }
    public PanelSmartCardReader[] Readers { get; set; }
  }

  public static class PanelSmartCardReaders {
    [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)]
    struct ReaderState {
      public IntPtr Reader;
      public IntPtr UserData;
      public uint CurrentState;
      public uint EventState;
      public uint AtrLength;
      [MarshalAs(UnmanagedType.ByValArray, SizeConst=36)] public byte[] Atr;
    }
    [DllImport("winscard.dll")]
    static extern int SCardEstablishContext(uint scope, IntPtr reserved1, IntPtr reserved2, out IntPtr context);
    [DllImport("winscard.dll")]
    static extern int SCardReleaseContext(IntPtr context);
    [DllImport("winscard.dll", EntryPoint="SCardListReadersW", CharSet=CharSet.Unicode)]
    static extern int SCardListReaders(IntPtr context, string groups, [Out] char[] readers, ref uint length);
    [DllImport("winscard.dll", EntryPoint="SCardGetStatusChangeW", CharSet=CharSet.Unicode)]
    static extern int SCardGetStatusChange(IntPtr context, uint timeout, [In, Out] ReaderState[] states, uint count);

    const uint ScopeUser = 0;      // SCARD_SCOPE_USER
    const uint StatePresent = 0x20;  // SCARD_STATE_PRESENT
    const int InsufficientBuffer = unchecked((int)0x80100008);  // SCARD_E_INSUFFICIENT_BUFFER

    // Windows stops the Smart Card service while the PC has no reader, so a
    // service that is not running means no reader, as in compat/devices/nfc.
    static bool NoReaders(int status) {
      return status == unchecked((int)0x8010002E) ||  // SCARD_E_NO_READERS_AVAILABLE
             status == unchecked((int)0x8010001D) ||  // SCARD_E_NO_SERVICE
             status == unchecked((int)0x8010001E);    // SCARD_E_SERVICE_STOPPED
    }

    public static PanelSmartCardObservation Observe() {
      PanelSmartCardObservation result = new PanelSmartCardObservation();
      result.Readers = new PanelSmartCardReader[0];
      IntPtr context;
      int status = SCardEstablishContext(ScopeUser, IntPtr.Zero, IntPtr.Zero, out context);
      if (status != 0) { result.Status = NoReaders(status) ? 0 : status; return result; }
      try {
        uint length = 0;
        char[] buffer = null;
        // A reader added between the two calls makes the list longer than the buffer:
        // the length is asked once more.
        for (int attempt = 0; attempt < 2; attempt++) {
          length = 0;
          buffer = null;
          status = SCardListReaders(context, null, null, ref length);
          if (status != 0 || length == 0) break;
          buffer = new char[length];
          status = SCardListReaders(context, null, buffer, ref length);
          if (status != InsufficientBuffer) break;
        }
        if (status != 0) { result.Status = NoReaders(status) ? 0 : status; return result; }
        if (buffer == null) return result;
        List<string> names = new List<string>();
        int end = (int)Math.Min(length, (uint)buffer.Length);
        int start = 0;
        for (int i = 0; i < end; i++) {
          if (buffer[i] != '\0') continue;
          if (i > start) names.Add(new string(buffer, start, i - start));
          start = i + 1;
        }
        ReaderState[] states = new ReaderState[names.Count];
        try {
          for (int i = 0; i < states.Length; i++) {
            states[i].Atr = new byte[36];
            states[i].Reader = Marshal.StringToHGlobalUni(names[i]);
          }
          // SCARD_STATE_UNAWARE: the current state comes back at once.
          int read = states.Length == 0 ? 0 : SCardGetStatusChange(context, 0, states, (uint)states.Length);
          PanelSmartCardReader[] readers = new PanelSmartCardReader[states.Length];
          for (int i = 0; i < states.Length; i++) {
            PanelSmartCardReader reader = new PanelSmartCardReader();
            reader.Name = names[i];
            reader.Atr = new byte[0];
            // Without the state, the names alone still list the readers.
            if (read == 0 && (states[i].EventState & StatePresent) != 0 &&
                states[i].Atr != null && states[i].AtrLength <= (uint)states[i].Atr.Length) {
              reader.Atr = new byte[states[i].AtrLength];
              Array.Copy(states[i].Atr, reader.Atr, (int)states[i].AtrLength);
            }
            readers[i] = reader;
          }
          result.Readers = readers;
        } finally {
          for (int i = 0; i < states.Length; i++) {
            if (states[i].Reader != IntPtr.Zero) Marshal.FreeHGlobal(states[i].Reader);
          }
        }
      } finally {
        SCardReleaseContext(context);
      }
      return result;
    }
  }
}
'@
    $loaded = $false
    try {
        $cacheDir = if (-not [string]::IsNullOrWhiteSpace($env:LOCALAPPDATA)) {
            Join-Path $env:LOCALAPPDATA 'Gesher\cache'
        } else {
            Join-Path ([IO.Path]::GetTempPath()) 'gesher-cache'
        }
        $keyInput = "{0}|{1}|{2}" -f $nativeSource, [Environment]::Version.ToString(), [IntPtr]::Size
        $sha = [Security.Cryptography.SHA256]::Create()
        try {
            $hashBytes = $sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($keyInput))
            $hash = ([BitConverter]::ToString($hashBytes) -replace '-', '').Substring(0, 16).ToLowerInvariant()
        } finally {
            $sha.Dispose()
        }
        $dllPath = Join-Path $cacheDir ("Gesher.PanelNative.{0}.dll" -f $hash)
        if ([IO.File]::Exists($dllPath)) {
            try {
                # Inspect the file without binding it. Windows PowerShell's CLR caches
                # failed LoadFrom calls, even after a corrupt file has been replaced.
                [void][Reflection.AssemblyName]::GetAssemblyName($dllPath)
                [void][Reflection.Assembly]::LoadFrom($dllPath)
                $loaded = $null -ne ('Gesher.PanelChangeMonitor' -as [type])
            } catch {
                $loaded = $false
            }
        }
        if (-not $loaded) {
            [void][IO.Directory]::CreateDirectory($cacheDir)
            $tempDll = Join-Path $cacheDir ("Gesher.PanelNative.{0}.{1}.tmp.dll" -f $hash, [Guid]::NewGuid().ToString('N'))
            try {
                Add-Type -TypeDefinition $nativeSource -OutputAssembly $tempDll -ErrorAction Stop
                try {
                    if ([IO.File]::Exists($dllPath)) {
                        [IO.File]::Delete($dllPath)
                    }
                    [IO.File]::Move($tempDll, $dllPath)
                    [void][Reflection.Assembly]::LoadFrom($dllPath)
                } catch {
                    if ([IO.File]::Exists($dllPath)) {
                        [void][Reflection.Assembly]::LoadFrom($dllPath)
                    } else {
                        throw
                    }
                }
                $loaded = $null -ne ('Gesher.PanelChangeMonitor' -as [type])
            } finally {
                if ([IO.File]::Exists($tempDll)) {
                    try { [IO.File]::Delete($tempDll) } catch { }
                }
            }
        }
    } catch {
        $loaded = $false
    }
    if (-not $loaded -and -not ('Gesher.PanelChangeMonitor' -as [type])) {
        Add-Type -TypeDefinition $nativeSource
    }
}
