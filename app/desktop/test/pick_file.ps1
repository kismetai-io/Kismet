# Answers the file dialog of a process, the way a person types a path and presses Open.
# Usage: pick_file.ps1 <process id> <file>
param([Parameter(Mandatory)][uint32]$ProcessId, [Parameter(Mandatory)][string]$File)
$ErrorActionPreference = 'Stop'
Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class FileDialog {
    const string Dialog = "#32770";
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern IntPtr FindWindowExW(IntPtr parent, IntPtr after, string type, string title);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr window, out uint pid);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr window);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern IntPtr SendMessageW(IntPtr window, uint message, IntPtr w, string l);
    [DllImport("user32.dll")] static extern bool PostMessageW(IntPtr window, uint message, IntPtr w, IntPtr l);
    static IntPtr Child(IntPtr parent, string type) { return parent == IntPtr.Zero ? parent : FindWindowExW(parent, IntPtr.Zero, type, null); }
    public static bool Answer(uint wanted, string file) {
        for (IntPtr w = IntPtr.Zero; (w = FindWindowExW(IntPtr.Zero, w, Dialog, null)) != IntPtr.Zero;) {
            uint pid;
            GetWindowThreadProcessId(w, out pid);
            IntPtr edit = Child(Child(Child(w, "ComboBoxEx32"), "ComboBox"), "Edit");
            if (pid != wanted || !IsWindowVisible(w) || edit == IntPtr.Zero) continue;
            SendMessageW(edit, 0x000C, IntPtr.Zero, file); // WM_SETTEXT
            PostMessageW(w, 0x0111, (IntPtr)1, IntPtr.Zero); // WM_COMMAND, IDOK
            return true;
        }
        return false;
    }
}
'@
$end = (Get-Date).AddSeconds(20)
while (-not [FileDialog]::Answer($ProcessId, $File)) {
    if ((Get-Date) -gt $end) { throw 'no file dialog' }
    Start-Sleep -Milliseconds 100
}
