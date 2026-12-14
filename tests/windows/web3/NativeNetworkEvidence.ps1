# CI-only read-only process/token evidence. Initialize before original test timers.
# Capture runs off the polling thread; Receive never waits or changes a result.
function Initialize-Web3NativeNetworkEvidence {
  if ('GesherWeb3NativeNetworkEvidence' -as [type]) { return }
  Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

public static class GesherWeb3NativeNetworkEvidence {
  const int MaxProcesses = 32, MaxDepth = 5, MaxSnapshots = 3, BudgetMs = 750;
  static readonly SemaphoreSlim Slots = new SemaphoreSlim(2,2);
  const uint Query = 0x1000, Synchronize = 0x100000, TokenQuery = 8;
  [StructLayout(LayoutKind.Sequential)] struct Time { public uint Low, High; }
  [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)] struct Entry {
    public uint Size, Usage, Pid; public UIntPtr Heap; public uint Module, Threads, Parent;
    public int Priority; public uint Flags;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst=260)] public string Image;
  }
  [DllImport("kernel32.dll", SetLastError=true)] static extern IntPtr OpenProcess(uint access, bool inherit, uint pid);
  [DllImport("kernel32.dll", SetLastError=true)] static extern bool CloseHandle(IntPtr handle);
  [DllImport("kernel32.dll", SetLastError=true)] static extern bool GetProcessTimes(IntPtr process, out Time created, out Time exited, out Time kernel, out Time user);
  [DllImport("kernel32.dll")] static extern uint WaitForSingleObject(IntPtr handle, uint timeout);
  [DllImport("kernel32.dll", SetLastError=true)] static extern IntPtr CreateToolhelp32Snapshot(uint flags, uint pid);
  [DllImport("kernel32.dll", EntryPoint="Process32FirstW", SetLastError=true)] static extern bool First(IntPtr snapshot, ref Entry entry);
  [DllImport("kernel32.dll", EntryPoint="Process32NextW", SetLastError=true)] static extern bool Next(IntPtr snapshot, ref Entry entry);
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool QueryFullProcessImageNameW(IntPtr process, uint flags, StringBuilder image, ref uint size);
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr window, out uint pid);
  [DllImport("advapi32.dll", SetLastError=true)] static extern bool OpenProcessToken(IntPtr process, uint access, out IntPtr token);
  [DllImport("advapi32.dll", SetLastError=true)] static extern bool GetTokenInformation(IntPtr token, int kind, IntPtr bytes, uint size, out uint used);
  [DllImport("advapi32.dll", SetLastError=true)] static extern bool ConvertSidToStringSidW(IntPtr sid, out IntPtr text);
  [DllImport("advapi32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool ConvertStringSidToSidW(string text, out IntPtr sid);
  [DllImport("advapi32.dll")] static extern bool EqualSid(IntPtr left, IntPtr right);
  [DllImport("kernel32.dll")] static extern IntPtr LocalFree(IntPtr memory);
  [DllImport("kernelbase.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool DeriveCapabilitySidsFromName(string name, out IntPtr groups, out uint groupCount, out IntPtr sids, out uint sidCount);
  sealed class Pin : IDisposable {
    public IntPtr Handle; public uint Pid, Parent; public ulong Birth; public int Depth;
    public void Dispose() { if (Handle != IntPtr.Zero) CloseHandle(Handle); Handle=IntPtr.Zero; }
  }
  public sealed class Capture {
    string text;
    internal void Complete(string value) { Interlocked.Exchange(ref text, value); }
    public string Take() { return Interlocked.Exchange(ref text, null); }
  }
  static ulong Created(IntPtr handle) {
    Time created, exited, kernel, user;
    if (!GetProcessTimes(handle, out created, out exited, out kernel, out user)) throw new Win32Exception();
    return ((ulong)created.High << 32) | created.Low;
  }
  static string SidText(IntPtr sid) {
    if (sid == IntPtr.Zero) return "none";
    IntPtr text;
    if (!ConvertSidToStringSidW(sid, out text)) return "unavailable:"+Marshal.GetLastWin32Error();
    try { return Marshal.PtrToStringUni(text); } finally { LocalFree(text); }
  }
  static IntPtr TokenValue(IntPtr token, int kind, out uint length) {
    uint size;
    GetTokenInformation(token, kind, IntPtr.Zero, 0, out size);
    if (size == 0 || size > 65536) throw new Win32Exception(Marshal.GetLastWin32Error());
    IntPtr bytes=Marshal.AllocHGlobal((int)size);
    if (GetTokenInformation(token, kind, bytes, size, out length)) return bytes;
    int error=Marshal.GetLastWin32Error(); Marshal.FreeHGlobal(bytes); throw new Win32Exception(error);
  }
  static string TokenSid(IntPtr token, int kind) {
    uint length; IntPtr bytes=TokenValue(token,kind,out length);
    if(length<IntPtr.Size) {Marshal.FreeHGlobal(bytes);throw new InvalidOperationException("token SID size");}
    try { return SidText(Marshal.ReadIntPtr(bytes)); } finally { Marshal.FreeHGlobal(bytes); }
  }
  static Dictionary<string,IntPtr> Capabilities() {
    var result=new Dictionary<string,IntPtr>();
    try {
    foreach(var pair in new[]{new[]{"nativeInternet","S-1-15-3-1"},new[]{"nativeLAN","S-1-15-3-3"}}) {
      IntPtr sid; if(ConvertStringSidToSidW(pair[1],out sid)) result.Add(pair[0],sid);
    }
    foreach(string name in new[]{"gesherInternet","gesherLan","gesherHostLoopback"}) {
      IntPtr groups=IntPtr.Zero,sids=IntPtr.Zero; uint groupCount=0,sidCount=0;
      try {
        if(DeriveCapabilitySidsFromName(name,out groups,out groupCount,out sids,out sidCount) && sidCount>0 && sidCount<=256) {
          result.Add(name,Marshal.ReadIntPtr(sids));
          for(uint i=1;i<sidCount;i++) LocalFree(Marshal.ReadIntPtr(sids,(int)i*IntPtr.Size));
          sidCount=0; // the first SID is now owned by result
        }
      } finally {
        for(uint i=0;i<groupCount && i<256;i++) LocalFree(Marshal.ReadIntPtr(groups,(int)i*IntPtr.Size));
        LocalFree(groups);
        for(uint i=0;i<sidCount && i<256;i++) LocalFree(Marshal.ReadIntPtr(sids,(int)i*IntPtr.Size));
        LocalFree(sids);
      }
    }
    return result;
    } catch {foreach(var pair in result) LocalFree(pair.Value);throw;}
  }
  static string Describe(Pin pin, Dictionary<string,IntPtr> wanted, Stopwatch watch) {
    if(watch.ElapsedMilliseconds>=BudgetMs) return "pid="+pin.Pid+" birth="+pin.Birth+" token-evidence-budget-exhausted";
    var image=new StringBuilder(32768); uint size=(uint)image.Capacity;
    string name=QueryFullProcessImageNameW(pin.Handle,0,image,ref size) ? System.IO.Path.GetFileName(image.ToString()) : "unavailable:"+Marshal.GetLastWin32Error();
    string prefix="pid="+pin.Pid+" birth="+pin.Birth+" parent="+pin.Parent+" depth="+pin.Depth+" image="+name;
    IntPtr token;
    if(!OpenProcessToken(pin.Handle,TokenQuery,out token)) return prefix+" token-unavailable="+Marshal.GetLastWin32Error();
    try {
      string user=TokenSid(token,1); uint length; IntPtr integer=TokenValue(token,29,out length); int contained;
      try {if(length<4) throw new InvalidOperationException("token flag size");contained=Marshal.ReadInt32(integer);} finally {Marshal.FreeHGlobal(integer);}
      string package=contained!=0 ? TokenSid(token,31) : "none";
      IntPtr caps=TokenValue(token,30,out length);
      try {
        if(length<4) throw new InvalidOperationException("token groups size");
        uint count=(uint)Marshal.ReadInt32(caps); if(count>256) throw new InvalidOperationException("capability bound");
        var enabled=new HashSet<string>(); int offset=IntPtr.Size==8 ? 8 : 4, stride=IntPtr.Size==8 ? 16 : 8;
        if(count!=0 && (ulong)offset+(ulong)count*(ulong)stride>length) throw new InvalidOperationException("token groups truncated");
        for(uint i=0;i<count;i++) {
          if(watch.ElapsedMilliseconds>=BudgetMs) throw new InvalidOperationException("token-evidence-budget-exhausted");
          IntPtr sid=Marshal.ReadIntPtr(caps,offset+(int)i*stride); uint flags=(uint)Marshal.ReadInt32(caps,offset+(int)i*stride+IntPtr.Size);
          if((flags&4)==0 || (flags&0x10)!=0) continue;
          foreach(var pair in wanted) if(EqualSid(sid,pair.Value)) enabled.Add(pair.Key);
        }
        var details=new StringBuilder(prefix+" user="+user+" appcontainer="+contained+" package="+package+" capability-count="+count);
        foreach(string flag in new[]{"nativeInternet","nativeLAN","gesherInternet","gesherLan","gesherHostLoopback"})
          details.Append(" "+flag+"="+(wanted.ContainsKey(flag) ? (enabled.Contains(flag)?"1":"0") : "unknown"));
        return details.ToString();
      } finally {Marshal.FreeHGlobal(caps);}
    } catch(Exception failure) {return prefix+" token-detail-unavailable="+failure.GetType().Name+":"+failure.Message;}
    finally {CloseHandle(token);}
  }
  static void Collect(IntPtr window, Capture capture) {
    var pins=new List<Pin>(); var wanted=new Dictionary<string,IntPtr>(); var output=new StringBuilder();
    var watch=Stopwatch.StartNew();
    try {
      uint rootPid; if(GetWindowThreadProcessId(window,out rootPid)==0 || rootPid==0) throw new InvalidOperationException("HWND has no live owner");
      IntPtr rootHandle=OpenProcess(Query|Synchronize,false,rootPid); if(rootHandle==IntPtr.Zero) throw new Win32Exception();
      var root=new Pin{Handle=rootHandle,Pid=rootPid}; pins.Add(root); root.Birth=Created(rootHandle);
      uint checkedPid;
      if(GetWindowThreadProcessId(window,out checkedPid)==0 || checkedPid!=rootPid || WaitForSingleObject(rootHandle,0)!=258)
        throw new InvalidOperationException("HWND owner retired before pin");
      wanted=Capabilities(); output.AppendLine("root "+Describe(root,wanted,watch));
      var described=new HashSet<uint>{rootPid};
      for(int round=0;round<MaxSnapshots && pins.Count<MaxProcesses && watch.ElapsedMilliseconds<BudgetMs;round++) {
        // A stale snapshot row must never be attributed to a reused PID.
        // Reject any retained process born after this snapshot began.
        ulong snapshotBirthLimit=(ulong)DateTime.UtcNow.ToFileTimeUtc();
        IntPtr snapshot=CreateToolhelp32Snapshot(2,0); if(snapshot==new IntPtr(-1)) throw new Win32Exception();
        var entries=new List<Entry>();
        try {
          var item=new Entry(); item.Size=(uint)Marshal.SizeOf(typeof(Entry));
          bool more=First(snapshot,ref item); int scanned=0;
          while(more && scanned++<16384 && watch.ElapsedMilliseconds<BudgetMs) {entries.Add(item);more=Next(snapshot,ref item);}
        } finally {CloseHandle(snapshot);}
        for(int parentIndex=0;parentIndex<pins.Count && pins.Count<MaxProcesses && watch.ElapsedMilliseconds<BudgetMs;parentIndex++) {
          Pin parent=pins[parentIndex]; if(parent.Depth>=MaxDepth) continue;
          foreach(Entry item in entries) {
            if(watch.ElapsedMilliseconds>=BudgetMs || pins.Count>=MaxProcesses) break;
            if(item.Parent!=parent.Pid || item.Pid==0 || described.Contains(item.Pid)) continue;
            described.Add(item.Pid); IntPtr handle=OpenProcess(Query|Synchronize,false,item.Pid);
            if(handle==IntPtr.Zero) {output.AppendLine("observed-parent="+parent.Pid+" child="+item.Pid+" handle-unavailable="+Marshal.GetLastWin32Error());continue;}
            var child=new Pin{Handle=handle,Pid=item.Pid,Parent=parent.Pid,Depth=parent.Depth+1};
            try {
              child.Birth=Created(handle);
              if(child.Birth<parent.Birth || child.Birth>snapshotBirthLimit || WaitForSingleObject(handle,0)!=258) {
                output.AppendLine("observed-parent="+parent.Pid+" child="+item.Pid+" provenance-unavailable=retired-or-post-snapshot-generation");
                child.Dispose();continue;
              }
              pins.Add(child);output.AppendLine("observed-descendant "+Describe(child,wanted,watch));
            } catch {child.Dispose();throw;}
          }
        }
        if(round+1<MaxSnapshots && watch.ElapsedMilliseconds+100<BudgetMs) Thread.Sleep(100);
      }
      output.AppendLine("bounded descendants-only evidence: processes="+pins.Count+" max="+MaxProcesses+" depth="+MaxDepth+" snapshots="+MaxSnapshots+" query-budget-ms="+BudgetMs+" elapsed-ms="+watch.ElapsedMilliseconds);
      output.AppendLine("Observed parent links plus retained process/birth pins. Budget checked between bounded synchronous OS queries; caller never waits. No command lines, socket attribution, or outside-tree broker coverage.");
    } catch(Exception failure) {output.AppendLine("evidence-unavailable="+failure.GetType().Name+":"+failure.Message);}
    finally {
      foreach(var pin in pins) pin.Dispose();
      foreach(var pair in wanted) LocalFree(pair.Value);
      Slots.Release();
      string text=output.ToString(); capture.Complete(text.Length<=32768 ? text : text.Substring(0,32768)+"\noutput-bound");
    }
  }
  public static Capture Start(IntPtr window) {
    var capture=new Capture();
    if(!Slots.Wait(0)) {capture.Complete("evidence-unavailable=worker-bound");return capture;}
    try {
      var worker=new Thread(()=>Collect(window,capture)); worker.IsBackground=true; worker.Name="web3-readonly-token-evidence"; worker.Start();
    } catch {Slots.Release();throw;}
    return capture;
  }
}
'@
}

function Start-Web3NativeNetworkEvidence([IntPtr] $Window) {
  # Initialize-Web3NativeNetworkEvidence must run before the original timers.
  try { return [GesherWeb3NativeNetworkEvidence]::Start($Window) }
  catch { Write-Host "INFO web3 native-token evidence unavailable: $_"; return $null }
}
function Receive-Web3NativeNetworkEvidence($Capture) {
  if ($null -eq $Capture) { return }
  $text = $Capture.Take()
  if ($text) { ($text -split "`n" | Where-Object { $_ }) | ForEach-Object { Write-Host "INFO web3 native-token $_" } }
}
