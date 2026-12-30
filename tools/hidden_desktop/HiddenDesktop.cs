// A private Win32 desktop in the current window station, and processes started on it. Windows a
// process opens there never reach the interactive desktop, so a test that opens one stays off screen.
// Each process runs in its own job object, so Kill and Dispose end everything it started as well.
// Loaded by run_hidden.ps1 and run_tests.ps1 through Add-Type.
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;

namespace EchoTools {

public sealed class HiddenProcess : IDisposable {
    IntPtr process, job, port;
    bool memoryCapHit;
    public int Id { get; private set; }

    internal HiddenProcess(IntPtr process, IntPtr job, IntPtr port, int id) { this.process = process; this.job = job; this.port = port; Id = id; }

    // False on timeout, and also as soon as the memory cap refuses an allocation (MemoryCapHit): a process whose
    // allocations fail may spin instead of exiting, so the caller ends it.
    public bool WaitForExit(int milliseconds) {
        if (port == IntPtr.Zero) return Native.WaitForSingleObject(process, milliseconds < 0 ? Native.INFINITE : (uint)milliseconds) == 0;
        var stopwatch = System.Diagnostics.Stopwatch.StartNew();
        while (true) {
            long left = milliseconds < 0 ? 250 : milliseconds - stopwatch.ElapsedMilliseconds;
            if (Native.WaitForSingleObject(process, (uint)Math.Max(0, Math.Min(left, 250))) == 0) return true;
            if (MemoryCapHit || left <= 0) return false;
        }
    }

    // True once the job's memory cap (HiddenDesktop.JobMemoryLimitBytes) refused an allocation, read from the
    // job's completion port.
    public bool MemoryCapHit {
        get {
            uint message;
            UIntPtr key;
            IntPtr detail;
            while (!memoryCapHit && port != IntPtr.Zero && Native.GetQueuedCompletionStatus(port, out message, out key, out detail, 0)) {
                memoryCapHit = message == Native.JOB_OBJECT_MSG_PROCESS_MEMORY_LIMIT || message == Native.JOB_OBJECT_MSG_JOB_MEMORY_LIMIT;
            }
            return memoryCapHit;
        }
    }

    public int ExitCode {
        get {
            uint code;
            if (!Native.GetExitCodeProcess(process, out code)) throw new Win32Exception();
            return unchecked((int)code);
        }
    }

    // Ends the process and every process it started, and waits up to 10 s for them to be gone, so the
    // files they held open are released.
    public void Kill() { EndTree(10000); }

    // Ends every process still in the job and waits up to `milliseconds` for them to be gone. False if
    // some are still there (one stuck in a driver call, say).
    public bool EndTree(int milliseconds) {
        Native.TerminateJobObject(job, 1);
        var stopwatch = System.Diagnostics.Stopwatch.StartNew();
        while (ActiveProcesses() > 0 && stopwatch.ElapsedMilliseconds < milliseconds) System.Threading.Thread.Sleep(20);
        return ActiveProcesses() == 0;
    }

    // True when `pid` is one of this job's processes.
    public bool Owns(int pid) {
        IntPtr handle = Native.OpenProcess(Native.PROCESS_QUERY_LIMITED_INFORMATION, false, pid);
        if (handle == IntPtr.Zero) return false;
        bool inJob;
        bool ok = Native.IsProcessInJob(handle, job, out inJob);
        Native.CloseHandle(handle);
        return ok && inJob;
    }

    public int ActiveProcesses() {
        var info = new Native.JOBOBJECT_BASIC_ACCOUNTING_INFORMATION();
        if (!Native.QueryInformationJobObject(job, Native.JobObjectBasicAccountingInformation, ref info,
                                              Marshal.SizeOf(info), IntPtr.Zero)) {
            throw new Win32Exception();
        }
        return (int)info.ActiveProcesses;
    }

    // The most memory (committed bytes) the job's processes held at once, over the run so far.
    public ulong PeakJobMemory() {
        var info = new Native.JOBOBJECT_EXTENDED_LIMIT_INFORMATION();
        if (!Native.QueryInformationJobObject(job, Native.JobObjectExtendedLimitInformation, ref info,
                                              Marshal.SizeOf(info), IntPtr.Zero)) {
            throw new Win32Exception();
        }
        return (ulong)info.PeakJobMemoryUsed;
    }

    // Moves every process of the job, and all it starts from now on, to another priority class.
    public bool SetPriorityClass(uint priorityClass) {
        var info = new Native.JOBOBJECT_EXTENDED_LIMIT_INFORMATION();
        int size = Marshal.SizeOf(info);
        if (!Native.QueryInformationJobObject(job, Native.JobObjectExtendedLimitInformation, ref info, size, IntPtr.Zero)) return false;
        info.BasicLimitInformation.LimitFlags |= Native.JOB_OBJECT_LIMIT_PRIORITY_CLASS;
        info.BasicLimitInformation.PriorityClass = priorityClass;
        return Native.SetInformationJobObject(job, Native.JobObjectExtendedLimitInformation, ref info, size);
    }

    // Closing the job kills whatever the process left running (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE).
    public void Dispose() {
        if (process != IntPtr.Zero) Native.CloseHandle(process);
        if (job != IntPtr.Zero) Native.CloseHandle(job);
        if (port != IntPtr.Zero) Native.CloseHandle(port);
        process = IntPtr.Zero;
        job = IntPtr.Zero;
        port = IntPtr.Zero;
    }
}

public sealed class HiddenDesktop : IDisposable {
    IntPtr desktop;
    public string Name { get; private set; }

    public HiddenDesktop() {
        Name = "echo_hidden_" + Native.GetCurrentProcessId() + "_" + Guid.NewGuid().ToString("N").Substring(0, 8);
        desktop = Native.CreateDesktopW(Name, IntPtr.Zero, IntPtr.Zero, 0, Native.GENERIC_ALL, IntPtr.Zero);
        if (desktop == IntPtr.Zero) throw new Win32Exception();
    }

    public IntPtr Handle { get { return desktop; } }

    // The ids of the processes that own a top-level window on this desktop, or on the caller's own
    // desktop (the one on screen) for CallerDesktopWindowOwners.
    public int[] WindowOwners() { return Owners(desktop); }
    public static int[] CallerDesktopWindowOwners() { return Owners(IntPtr.Zero); }

    // "title [class] pid N" for each visible top-level window on this desktop: what a run that hangs is
    // waiting on, such as an assert or error dialog nobody can see.
    public string[] VisibleWindows() {
        var windows = new System.Collections.Generic.List<string>();
        Native.EnumWindowsProc add = (hwnd, _) => {
            if (!Native.IsWindowVisible(hwnd)) return true;
            var title = new StringBuilder(256);
            var cls = new StringBuilder(256);
            Native.GetWindowTextW(hwnd, title, title.Capacity);
            Native.GetClassNameW(hwnd, cls, cls.Capacity);
            uint pid;
            Native.GetWindowThreadProcessId(hwnd, out pid);
            windows.Add("\"" + title + "\" [" + cls + "] pid " + pid);
            return true;
        };
        Native.EnumDesktopWindows(desktop, add, IntPtr.Zero);
        return windows.ToArray();
    }

    static int[] Owners(IntPtr on) {
        var owners = new System.Collections.Generic.HashSet<int>();
        Native.EnumWindowsProc add = (hwnd, _) => {
            uint pid;
            Native.GetWindowThreadProcessId(hwnd, out pid);
            owners.Add((int)pid);
            return true;
        };
        if (on == IntPtr.Zero) Native.EnumWindows(add, IntPtr.Zero);
        else Native.EnumDesktopWindows(on, add, IntPtr.Zero);
        var result = new int[owners.Count];
        owners.CopyTo(result);
        return result;
    }

    // `commandLine` is the full command line, program first, quoted as CreateProcess expects. Output goes
    // to the two files (created or truncated); stdin reads NUL. The process starts suspended and resumes
    // only once it is in its job, so nothing it starts can escape the job. A crash ends it at once
    // rather than waiting on an error box nobody can see.
    // Commit cap for each started process tree, and for each process in it; 0 leaves it uncapped.
    public ulong JobMemoryLimitBytes { get; set; }
    // Priority class of the started process and all it starts (IDLE_PRIORITY_CLASS 0x40, BELOW_NORMAL 0x4000), held by
    // the job where Windows allows it; 0 inherits ours.
    public uint PriorityClass { get; set; }
    // Low I/O and low page priority for the started process, set before it runs.
    public bool BackgroundHints { get; set; }

    // A process's I/O priority (0 very low .. 2 normal), and below its page priority (1 very low .. 5 normal); -1 if unreadable.
    public static int IoPriorityOf(int pid) {
        IntPtr handle = Native.OpenProcess(Native.PROCESS_QUERY_INFORMATION, false, pid);
        if (handle == IntPtr.Zero) return -1;
        int priority;
        int status = Native.NtQueryInformationProcess(handle, Native.ProcessIoPriority, out priority, 4, IntPtr.Zero);
        Native.CloseHandle(handle);
        return status == 0 ? priority : -1;
    }

    public static int MemoryPriorityOf(int pid) {
        IntPtr handle = Native.OpenProcess(Native.PROCESS_QUERY_INFORMATION, false, pid);
        if (handle == IntPtr.Zero) return -1;
        uint priority;
        bool ok = Native.GetProcessInformation(handle, Native.ProcessMemoryPriority, out priority, 4);
        Native.CloseHandle(handle);
        return ok ? (int)priority : -1;
    }

    public HiddenProcess Start(string commandLine, string workingDirectory, string stdoutPath, string stderrPath) {
        Native.SetErrorMode(Native.SEM_FAILCRITICALERRORS | Native.SEM_NOGPFAULTERRORBOX);
        IntPtr job = Native.CreateJobObjectW(IntPtr.Zero, null);
        if (job == IntPtr.Zero) throw new Win32Exception();
        IntPtr port = IntPtr.Zero;
        var limits = new Native.JOBOBJECT_EXTENDED_LIMIT_INFORMATION();
        limits.BasicLimitInformation.LimitFlags = Native.JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (PriorityClass != 0) {
            limits.BasicLimitInformation.LimitFlags |= Native.JOB_OBJECT_LIMIT_PRIORITY_CLASS;
            limits.BasicLimitInformation.PriorityClass = PriorityClass;
        }
        if (JobMemoryLimitBytes > 0) {
            limits.BasicLimitInformation.LimitFlags |= Native.JOB_OBJECT_LIMIT_JOB_MEMORY | Native.JOB_OBJECT_LIMIT_PROCESS_MEMORY;
            limits.JobMemoryLimit = (UIntPtr)JobMemoryLimitBytes;
            limits.ProcessMemoryLimit = (UIntPtr)JobMemoryLimitBytes;
            port = Native.CreateIoCompletionPort(Native.INVALID_HANDLE_VALUE, IntPtr.Zero, UIntPtr.Zero, 1);
            var association = new Native.JOBOBJECT_ASSOCIATE_COMPLETION_PORT { CompletionKey = IntPtr.Zero, CompletionPort = port };
            if (port == IntPtr.Zero
                || !Native.SetInformationJobObject(job, Native.JobObjectAssociateCompletionPortInformation, ref association, Marshal.SizeOf(association))) {
                var error = new Win32Exception();
                if (port != IntPtr.Zero) Native.CloseHandle(port);
                Native.CloseHandle(job);
                throw error;
            }
        }
        bool limited = Native.SetInformationJobObject(job, Native.JobObjectExtendedLimitInformation, ref limits, Marshal.SizeOf(limits));
        if (!limited && PriorityClass != 0) {
            // A job priority limit may need SE_INC_BASE_PRIORITY_NAME; the creation flag below still sets the class,
            // and the processes it starts inherit Idle and BelowNormal.
            limits.BasicLimitInformation.LimitFlags &= ~Native.JOB_OBJECT_LIMIT_PRIORITY_CLASS;
            limited = Native.SetInformationJobObject(job, Native.JobObjectExtendedLimitInformation, ref limits, Marshal.SizeOf(limits));
        }
        if (!limited) {
            var error = new Win32Exception();
            if (port != IntPtr.Zero) Native.CloseHandle(port);
            Native.CloseHandle(job);
            throw error;
        }
        var inherit = new Native.SECURITY_ATTRIBUTES();
        inherit.nLength = Marshal.SizeOf(inherit);
        inherit.bInheritHandle = true;
        IntPtr stdin = Native.Open("NUL", Native.GENERIC_READ, Native.OPEN_EXISTING, ref inherit);
        IntPtr stdout = Native.Open(stdoutPath, Native.GENERIC_WRITE, Native.CREATE_ALWAYS, ref inherit);
        IntPtr stderr = IntPtr.Zero;
        try {
            stderr = Native.Open(stderrPath, Native.GENERIC_WRITE, Native.CREATE_ALWAYS, ref inherit);
            var si = new Native.STARTUPINFO();
            si.cb = Marshal.SizeOf(si);
            si.lpDesktop = Name;
            si.dwFlags = Native.STARTF_USESTDHANDLES;
            si.hStdInput = stdin;
            si.hStdOutput = stdout;
            si.hStdError = stderr;
            Native.PROCESS_INFORMATION pi;
            var line = new StringBuilder(commandLine);
            if (!Native.CreateProcessW(null, line, IntPtr.Zero, IntPtr.Zero, true,
                                       Native.CREATE_NO_WINDOW | Native.CREATE_SUSPENDED | PriorityClass, IntPtr.Zero,
                                       workingDirectory, ref si, out pi)) {
                int code = Marshal.GetLastWin32Error();
                var error = new Win32Exception(code, "CreateProcess failed (" + new Win32Exception(code).Message + ") for: " + commandLine);
                if (port != IntPtr.Zero) Native.CloseHandle(port);
                Native.CloseHandle(job);
                throw error;
            }
            if (!Native.AssignProcessToJobObject(job, pi.hProcess)) {
                var error = new Win32Exception();
                Native.TerminateProcess(pi.hProcess, 1);
                Native.CloseHandle(pi.hThread);
                Native.CloseHandle(pi.hProcess);
                if (port != IntPtr.Zero) Native.CloseHandle(port);
                Native.CloseHandle(job);
                throw error;
            }
            if (BackgroundHints) {
                // Hints only: a refusal leaves the defaults, and run_tests -GuardSelftest reads both back.
                int io = Native.IO_PRIORITY_LOW;
                Native.NtSetInformationProcess(pi.hProcess, Native.ProcessIoPriority, ref io, 4);
                uint page = Native.MEMORY_PRIORITY_LOW;
                Native.SetProcessInformation(pi.hProcess, Native.ProcessMemoryPriority, ref page, 4);
            }
            Native.ResumeThread(pi.hThread);
            Native.CloseHandle(pi.hThread);
            return new HiddenProcess(pi.hProcess, job, port, pi.dwProcessId);
        } finally {
            Native.CloseHandle(stdin);
            Native.CloseHandle(stdout);
            if (stderr != IntPtr.Zero) Native.CloseHandle(stderr);
        }
    }

    public void Dispose() {
        if (desktop != IntPtr.Zero) Native.CloseDesktop(desktop);
        desktop = IntPtr.Zero;
    }
}

static class Native {
    public const uint GENERIC_ALL = 0x10000000, GENERIC_READ = 0x80000000, GENERIC_WRITE = 0x40000000;
    public const uint OPEN_EXISTING = 3, CREATE_ALWAYS = 2, FILE_SHARE_READ_WRITE = 3;
    public const uint STARTF_USESTDHANDLES = 0x100, CREATE_NO_WINDOW = 0x08000000, CREATE_SUSPENDED = 0x4, INFINITE = 0xFFFFFFFF;
    public const uint JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE = 0x2000, JOB_OBJECT_LIMIT_JOB_MEMORY = 0x200, SEM_FAILCRITICALERRORS = 0x1, SEM_NOGPFAULTERRORBOX = 0x2;
    public const uint JOB_OBJECT_LIMIT_PRIORITY_CLASS = 0x20, PROCESS_QUERY_LIMITED_INFORMATION = 0x1000, PROCESS_QUERY_INFORMATION = 0x400, MEMORY_PRIORITY_LOW = 2;
    public const int ProcessIoPriority = 33, ProcessMemoryPriority = 0, IO_PRIORITY_LOW = 1;
    public const uint JOB_OBJECT_LIMIT_PROCESS_MEMORY = 0x100, JOB_OBJECT_MSG_PROCESS_MEMORY_LIMIT = 9, JOB_OBJECT_MSG_JOB_MEMORY_LIMIT = 10;
    public const int JobObjectBasicAccountingInformation = 1, JobObjectAssociateCompletionPortInformation = 7, JobObjectExtendedLimitInformation = 9;
    public static readonly IntPtr INVALID_HANDLE_VALUE = new IntPtr(-1);

    [StructLayout(LayoutKind.Sequential)]
    public struct JOBOBJECT_BASIC_LIMIT_INFORMATION {
        public long PerProcessUserTimeLimit, PerJobUserTimeLimit;
        public uint LimitFlags;
        public UIntPtr MinimumWorkingSetSize, MaximumWorkingSetSize;
        public uint ActiveProcessLimit;
        public UIntPtr Affinity;
        public uint PriorityClass, SchedulingClass;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct IO_COUNTERS { public ulong Reads, Writes, Others, ReadBytes, WriteBytes, OtherBytes; }
    [StructLayout(LayoutKind.Sequential)]
    public struct JOBOBJECT_EXTENDED_LIMIT_INFORMATION {
        public JOBOBJECT_BASIC_LIMIT_INFORMATION BasicLimitInformation;
        public IO_COUNTERS IoInfo;
        public UIntPtr ProcessMemoryLimit, JobMemoryLimit, PeakProcessMemoryUsed, PeakJobMemoryUsed;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct JOBOBJECT_ASSOCIATE_COMPLETION_PORT { public IntPtr CompletionKey, CompletionPort; }
    [StructLayout(LayoutKind.Sequential)]
    public struct JOBOBJECT_BASIC_ACCOUNTING_INFORMATION {
        public long TotalUserTime, TotalKernelTime, ThisPeriodTotalUserTime, ThisPeriodTotalKernelTime;
        public uint TotalPageFaultCount, TotalProcesses, ActiveProcesses, TotalTerminatedProcesses;
    }
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern IntPtr CreateJobObjectW(IntPtr attributes, string name);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool SetInformationJobObject(IntPtr job, int infoClass, ref JOBOBJECT_EXTENDED_LIMIT_INFORMATION info, int length);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool QueryInformationJobObject(IntPtr job, int infoClass, ref JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info,
                                                        int length, IntPtr returnLength);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool QueryInformationJobObject(IntPtr job, int infoClass, ref JOBOBJECT_EXTENDED_LIMIT_INFORMATION info,
                                                        int length, IntPtr returnLength);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool SetInformationJobObject(IntPtr job, int infoClass, ref JOBOBJECT_ASSOCIATE_COMPLETION_PORT info, int length);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern IntPtr CreateIoCompletionPort(IntPtr file, IntPtr existingPort, UIntPtr key, uint threads);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool GetQueuedCompletionStatus(IntPtr port, out uint bytes, out UIntPtr key, out IntPtr overlapped, uint milliseconds);
    [DllImport("kernel32.dll", SetLastError = true)] public static extern bool AssignProcessToJobObject(IntPtr job, IntPtr process);
    [DllImport("kernel32.dll", SetLastError = true)] public static extern bool TerminateJobObject(IntPtr job, uint code);
    [DllImport("kernel32.dll", SetLastError = true)] public static extern uint ResumeThread(IntPtr thread);
    [DllImport("kernel32.dll")] public static extern uint SetErrorMode(uint mode);
    [DllImport("kernel32.dll", SetLastError = true)] public static extern IntPtr OpenProcess(uint access, bool inherit, int pid);
    [DllImport("kernel32.dll", SetLastError = true)] public static extern bool IsProcessInJob(IntPtr process, IntPtr job, out bool result);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool SetProcessInformation(IntPtr process, int infoClass, ref uint info, uint size);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool GetProcessInformation(IntPtr process, int infoClass, out uint info, uint size);
    [DllImport("ntdll.dll")] public static extern int NtSetInformationProcess(IntPtr process, int infoClass, ref int info, int size);
    [DllImport("ntdll.dll")] public static extern int NtQueryInformationProcess(IntPtr process, int infoClass, out int info, int size, IntPtr returned);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr hwnd);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr hwnd, StringBuilder text, int max);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassNameW(IntPtr hwnd, StringBuilder text, int max);

    [StructLayout(LayoutKind.Sequential)]
    public struct SECURITY_ATTRIBUTES { public int nLength; public IntPtr lpSecurityDescriptor; public bool bInheritHandle; }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct STARTUPINFO {
        public int cb; public string lpReserved; public string lpDesktop; public string lpTitle;
        public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute;
        public uint dwFlags; public short wShowWindow, cbReserved2; public IntPtr lpReserved2;
        public IntPtr hStdInput, hStdOutput, hStdError;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct PROCESS_INFORMATION { public IntPtr hProcess, hThread; public int dwProcessId, dwThreadId; }

    public delegate bool EnumWindowsProc(IntPtr hwnd, IntPtr lParam);

    public static IntPtr Open(string path, uint access, uint disposition, ref SECURITY_ATTRIBUTES sa) {
        IntPtr h = CreateFileW(path, access, FILE_SHARE_READ_WRITE, ref sa, disposition, 0x80, IntPtr.Zero);
        if (h == new IntPtr(-1)) throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot open " + path);
        return h;
    }

    [DllImport("user32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern IntPtr CreateDesktopW(string name, IntPtr device, IntPtr devmode, uint flags, uint access, IntPtr sa);
    [DllImport("user32.dll", SetLastError = true)] public static extern bool CloseDesktop(IntPtr desktop);
    [DllImport("user32.dll")] public static extern bool EnumWindows(EnumWindowsProc callback, IntPtr lParam);
    [DllImport("user32.dll")] public static extern bool EnumDesktopWindows(IntPtr desktop, EnumWindowsProc callback, IntPtr lParam);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern bool CreateProcessW(string application, StringBuilder commandLine, IntPtr processAttributes,
                                             IntPtr threadAttributes, bool inheritHandles, uint creationFlags,
                                             IntPtr environment, string currentDirectory, ref STARTUPINFO startupInfo,
                                             out PROCESS_INFORMATION processInformation);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern IntPtr CreateFileW(string path, uint access, uint share, ref SECURITY_ATTRIBUTES sa, uint disposition,
                                            uint flags, IntPtr template);
    [DllImport("kernel32.dll")] public static extern uint WaitForSingleObject(IntPtr handle, uint milliseconds);
    [DllImport("kernel32.dll", SetLastError = true)] public static extern bool GetExitCodeProcess(IntPtr process, out uint code);
    [DllImport("kernel32.dll")] public static extern bool TerminateProcess(IntPtr process, uint code);
    [DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32.dll")] public static extern uint GetCurrentProcessId();
}

}
