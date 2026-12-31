# Starts the real app (app\app.ps1, unchanged) in a scratch copy with made-up games and goes through its screens from inside the process: a
# mistake that only shows when a window opens must not reach the players, whose app updates itself. At 96 and at 144 dpi, side by side.
# Run:  powershell -NoProfile -ExecutionPolicy Bypass -File tests\app-screens.ps1 -Windows        (prints "app screens: 0 failed")
#
# It opens windows, so without -Windows (or the variable CI, which build machines set) it leaves them out and says so.
#   -App <folder>   another copy of the project whose app is tested (default: the one this file is in)
#   -Out <folder>   where the pictures of the windows and the notes go (default: build\app-screens)
#   -Dpi <list>     default 96, 144
#
# Nothing is downloaded, sent or opened: no look for updates; the app's Start-Process and the sending of a report are replaced. The build tools
# are stand-ins: a small bash.exe that says what scripts/port.sh says about a damaged disc image, and ends with 1.
# What fails it: a step that does not come in time, an error the app did not expect ($Error, app.log), any message box, a text that does not
# fit its label or button, a control that sticks out of its place, a wrong exit code, a process that is left over.
param([switch]$Windows, [string]$App = '', [string]$Out = '', [int[]]$Dpi = @(96, 144), [string]$DriveInside = '')
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2

# The app and this file share one scope (see the end of the second part), so everything here is called Drive...
$DriveCode = @'
using System; using System.Collections.Generic; using System.Drawing; using System.IO; using System.Runtime.InteropServices; using System.Text; using System.Threading;
public static class DriveWin {
    delegate bool Each(IntPtr h, IntPtr l);
    struct Box { public int L, T, R, B; }
    [DllImport("user32.dll")] static extern bool EnumWindows(Each e, IntPtr l);
    [DllImport("user32.dll")] static extern bool EnumChildWindows(IntPtr h, Each e, IntPtr l);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetClassName(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr h, out Box r);
    [DllImport("user32.dll")] static extern bool PrintWindow(IntPtr h, IntPtr dc, uint how);
    [DllImport("user32.dll")] static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
    [DllImport("user32.dll")] static extern int GetDlgCtrlID(IntPtr h);
    static readonly List<string> boxes = new List<string>();
    static string Class(IntPtr h) { StringBuilder s = new StringBuilder(64); GetClassName(h, s, 64); return s.ToString(); }
    static string Words(IntPtr h) { StringBuilder s = new StringBuilder(4000); GetWindowText(h, s, 4000); return s.ToString(); }
    public static void Key(IntPtr h, int key) { PostMessage(h, 0x100, (IntPtr)key, (IntPtr)1); }
    public static void Shot(IntPtr h, string file) {
        Box r; GetWindowRect(h, out r);
        using (Bitmap b = new Bitmap(Math.Max(1, r.R - r.L), Math.Max(1, r.B - r.T))) {
            using (Graphics g = Graphics.FromImage(b)) { IntPtr dc = g.GetHdc(); PrintWindow(h, dc, 2); g.ReleaseHdc(dc); }
            b.Save(file);
        }
    }
    // The message boxes of this process that came since the last call.
    public static string[] Boxes() { lock (boxes) { string[] all = boxes.ToArray(); boxes.Clear(); return all; } }
    // Writes down every message box and presses its first button. A thread of its own: a box can come before the app's window is there.
    public static void Watch(string folder) {
        uint me = (uint)System.Diagnostics.Process.GetCurrentProcess().Id;
        Dictionary<IntPtr, bool> seen = new Dictionary<IntPtr, bool>();
        Thread t = new Thread(delegate() {
            while (true) {
                Thread.Sleep(200);
                List<IntPtr> found = new List<IntPtr>();
                EnumWindows(delegate(IntPtr h, IntPtr l) { uint pid; GetWindowThreadProcessId(h, out pid); if (pid == me && IsWindowVisible(h) && Class(h) == "#32770") found.Add(h); return true; }, IntPtr.Zero);
                foreach (IntPtr h in found) {
                    bool known = seen.ContainsKey(h);
                    seen[h] = true;
                    if (!known) Thread.Sleep(200);   // until it is painted
                    string said = ""; IntPtr button = IntPtr.Zero;
                    EnumChildWindows(h, delegate(IntPtr c, IntPtr l) {
                        if (Class(c) == "Static") said += Words(c); else if (Class(c) == "Button" && button == IntPtr.Zero) button = c;
                        return true; }, IntPtr.Zero);
                    if (!known) {
                        lock (boxes) boxes.Add(said);
                        File.AppendAllText(Path.Combine(folder, "boxes.txt"), said + "\r\n");
                        try { Shot(h, Path.Combine(folder, "box" + seen.Count + ".png")); } catch { }
                    }
                    // (WM_COMMAND with the button's number: a click message does nothing while the box is not the active window)
                    if (button != IntPtr.Zero) PostMessage(h, 0x111, (IntPtr)GetDlgCtrlID(button), button); else PostMessage(h, 0x10, IntPtr.Zero, IntPtr.Zero);
                }
            }
        });
        t.IsBackground = true; t.Start();
    }
}
'@

# ---------------------------------------------------------------------------------------------------------------------
# The first part: the scratch copies, one process for each dpi, and what is left of them
if (-not $DriveInside) {
    if (-not $Windows -and -not $env:CI) { 'app screens: skipped, it opens windows (start it with -Windows)'; exit 0 }
    $limit = 150   # seconds for a whole run
    $here = Split-Path -Parent $PSScriptRoot
    if (-not $App) { $App = $here }
    if (-not $Out) { $Out = Join-Path $here 'build\app-screens' }
    $system32 = Join-Path $env:SystemRoot 'System32'
    $scratch = Join-Path ([IO.Path]::GetFullPath([IO.Path]::GetTempPath())) ('ps2-screens-' + [guid]::NewGuid().ToString('N').Substring(0, 6))
    $damaged = 'the disc has no SYSTEM.CNF, so it is not a PlayStation 2 game disc (or the image is damaged)'
    $failed = @()
    if (-not (Select-String -LiteralPath (Join-Path $App 'scripts\port.sh') -Pattern $damaged -SimpleMatch -Quiet)) { $failed += "scripts/port.sh does not say this any more: $damaged" }

    function New-ScratchApp([string]$to) {
        New-Item -ItemType Directory -Force -Path $to, "$to\isos", "$to\tools\portable\mingit\usr\bin", "$to\build\tools" | Out-Null
        foreach ($folder in 'app', 'scripts', 'assets') { Copy-Item -LiteralPath (Join-Path $App $folder) -Destination $to -Recurse }
        foreach ($file in 'build\tools\eerecomp.exe', 'build\tools\vurecomp.exe', 'third_party\wgpu-native\lib\libwgpu_native.a', 'third_party\sdl2\lib\libSDL2.dll.a') {
            New-Item -ItemType File -Force -Path "$to\$file" | Out-Null
        }
        # Two built games with both renderers; one has a log, the other a vector program recorded after its build (Make it faster).
        $image = New-Object byte[] (200 * 2048)
        [IO.File]::WriteAllBytes("$to\isos\not-a-disc.iso", $image)
        [Text.Encoding]::ASCII.GetBytes('xCD001').CopyTo($image, 0x8000); $image[0x8000] = 1
        [IO.File]::WriteAllBytes("$to\isos\damaged.iso", $image)
        [IO.File]::WriteAllBytes("$to\isos\demo.iso", $image)
        foreach ($name in 'demo-one', 'demo-two') {
            New-Item -ItemType Directory -Force -Path "$to\build\native-$name", "$to\games\$name\logs" | Out-Null
            New-Item -ItemType File -Path "$to\build\native-$name\ps2run.exe" | Out-Null
            Set-Content -LiteralPath "$to\build\native-$name\.port-config" -Value 'test pcsx2-renderer' -Encoding ASCII
            @{ name = $name; source = "$to\isos\demo.iso"; built = '2026-01-02T10:00:00'; took = '600'; elf = 'games\none.elf'; iso = 'isos\demo.iso' } | ConvertTo-Json | Set-Content -LiteralPath "$to\games\$name\app.json" -Encoding UTF8
        }
        Set-Content -LiteralPath "$to\games\demo-one\logs\ps2run_2026-01-02_11-00-00.log" -Value 'a made-up log', 'its last line' -Encoding ASCII
        New-Item -ItemType File -Force -Path "$to\games\demo-two\vu1\0001.bin" | Out-Null
        (Get-Item -LiteralPath "$to\games\demo-two\vu1\0001.bin").LastWriteTime = (Get-Date).AddMinutes(1)
        # The tools count as installed and are not there, except for the stand-in bash.exe.
        & {
            . "$to\scripts\portable.ps1"
            foreach ($tool in $tools) {
                $probe = Join-Path (Join-Path $Dir $tool.Name) $tool.Probe
                New-Item -ItemType Directory -Force -Path (Split-Path $probe) | Out-Null
                New-Item -ItemType File -Force -Path $probe | Out-Null
                Set-Content -LiteralPath (Marker $tool) -Value (Stamp $tool) -Encoding ASCII
            }
        }
        Set-Content -LiteralPath "$to\tools\portable\env.ps1" -Value 'param([string[]]$Keep = @(), [switch]$Quiet)' -Encoding ASCII
        Copy-Item -LiteralPath $bash -Destination "$to\tools\portable\mingit\usr\bin\bash.exe" -Force
    }

    New-Item -ItemType Directory -Force -Path $scratch | Out-Null
    $runs = @()
    try {
        $bash = Join-Path $scratch 'bash.exe'
        Add-Type -OutputType ConsoleApplication -OutputAssembly $bash -TypeDefinition ('public static class P { public static int Main(string[] a) {
            string line = string.Join(" ", a); System.IO.File.AppendAllText("bash-calls.txt", line + "\r\n");
            System.Console.WriteLine("this is not port.sh, only its stand-in"); System.Threading.Thread.Sleep(2500);
            System.Console.Error.WriteLine(line.Contains("scripts/port.sh") && line.Contains("damaged.iso") ? "' + $damaged + '" : "called in a wrong way: " + line);
            return 1; } }')
        foreach ($d in $Dpi) {
            $run = @{ Dpi = $d; Root = Join-Path $scratch "$d"; Out = Join-Path $Out "$d" }
            New-ScratchApp $run.Root
            New-Item -ItemType Directory -Force -Path $run.Out | Out-Null
            Get-ChildItem -LiteralPath $run.Out -File | Where-Object { $_.Extension -in '.png', '.txt' } | Remove-Item
            $runs += $run
        }
        $kept = @{}
        $set = @{ PS2APP_NO_UPDATE_CHECK = '1'; PS2APP_REPORT_TEST = 'http://127.0.0.1:9/none'; PS2APP_TEST_DPI = ''; DRIVE_OUT = '' }
        foreach ($key in $set.Keys) { $kept[$key] = [Environment]::GetEnvironmentVariable($key) }
        foreach ($run in $runs) {
            $set.PS2APP_TEST_DPI = "$($run.Dpi)"; $set.DRIVE_OUT = $run.Out
            foreach ($key in $set.Keys) { [Environment]::SetEnvironmentVariable($key, $set[$key]) }
            # the options of Start.cmd
            $run.Process = Start-Process "$system32\WindowsPowerShell\v1.0\powershell.exe" -PassThru -NoNewWindow -RedirectStandardOutput "$($run.Out)\output.txt" -RedirectStandardError "$($run.Out)\errors.txt" `
                -ArgumentList ('-NoLogo -NoProfile -STA -ExecutionPolicy Bypass -File "{0}" -DriveInside "{1}"' -f $PSCommandPath, $run.Root)
            [void]$run.Process.Handle   # without it there is no ExitCode later
        }
        foreach ($key in $kept.Keys) { [Environment]::SetEnvironmentVariable($key, $kept[$key]) }
        $clock = [Diagnostics.Stopwatch]::StartNew()
        foreach ($run in $runs) {
            $p = $run.Process
            $inTime = $p.WaitForExit([int][Math]::Max(1000, $limit * 1000 - $clock.ElapsedMilliseconds))
            if (-not $inTime) { & "$system32\taskkill.exe" /PID $p.Id /T /F | Out-Null; [void]$p.WaitForExit(5000) }
            $notes = @(Get-Content -LiteralPath "$($run.Out)\steps.txt" -ErrorAction SilentlyContinue)
            $lines = @($notes | Where-Object { $_ -like 'FAIL: *' } | ForEach-Object { $_.Substring(6) })
            if (-not $inTime) { $lines += "not done after $limit s; the last note: $(if ($notes) { $notes[-1] } else { 'none' })" }
            elseif ($notes -notcontains 'the app has ended') { $lines += "the app stopped in the middle; the last note: $(if ($notes) { $notes[-1] } else { 'none' })" }
            if ($inTime -and $p.ExitCode -ne 0 -and -not $lines) { $lines += "exit code $($p.ExitCode)" }
            foreach ($file in 'boxes.txt', 'errors.txt') {   # (a box that came before the first step stands only there)
                $text = "$(Get-Content -LiteralPath "$($run.Out)\$file" -Raw -ErrorAction SilentlyContinue)".Trim()
                if ($text -and -not ($file -eq 'boxes.txt' -and ($lines -like '*a message box*'))) { $lines += "${file}: $text" }
            }
            $wait = [Diagnostics.Stopwatch]::StartNew()
            do {
                $left = @(Get-CimInstance Win32_Process | Where-Object { "$($_.CommandLine)|$($_.ExecutablePath)" -like "*$(Split-Path $scratch -Leaf)\$($run.Dpi)*" })
                if ($left) { Start-Sleep -Milliseconds 300 }
            } while ($left -and $wait.Elapsed.TotalSeconds -lt 4)
            foreach ($one in $left) { $lines += "left running: $($one.Name)"; & "$system32\taskkill.exe" /PID $one.ProcessId /T /F | Out-Null }
            '{0} dpi: {1} steps, {2} pictures, {3:N0} s, exit code {4}' -f $run.Dpi, @($notes -like 'ok: *').Count, @(Get-ChildItem -LiteralPath $run.Out -Filter *.png).Count, $clock.Elapsed.TotalSeconds, $p.ExitCode
            $failed += @($lines | ForEach-Object { "$($run.Dpi) dpi: $_" })
        }
    } finally {
        foreach ($run in $runs) { if ($run.ContainsKey('Process') -and -not $run.Process.HasExited) { & "$system32\taskkill.exe" /PID $run.Process.Id /T /F | Out-Null } }
        for ($try = 1; $try -le 10; $try++) { try { Remove-Item -LiteralPath $scratch -Recurse -Force; break } catch { Start-Sleep -Milliseconds 300 } }
    }
    foreach ($line in $failed) { "FAIL: $line" }
    "app screens: $($failed.Count) failed"
    if ($failed) { "the pictures and notes are in $Out"; exit 1 }
    exit 0
}

# ---------------------------------------------------------------------------------------------------------------------
# The second part: inside the app's process. A timer takes one step after another; a step is something to do, and what must be true after it.
$DriveOut = $env:DRIVE_OUT
Remove-Variable Windows, App, Out, Dpi   # the app has a $Dpi of its own, which must not get the type of this one
$DriveFailed = 0
$DriveSteps = New-Object 'Collections.Generic.Queue[object]'
$DriveNow = $null; $DriveCount = 0; $DriveEnded = $false; $DriveSaid = @{}
$DriveOpened = @()
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type -TypeDefinition $DriveCode -ReferencedAssemblies System.Drawing
[DriveWin]::Watch($DriveOut)

function Write-Drive([string]$text) { [IO.File]::AppendAllText((Join-Path $DriveOut 'steps.txt'), ($text -replace '\s*[\r\n]+\s*', ' | ') + "`r`n") }
# $key: the same thing seen again on a later screen is said only once
function Write-DriveFail([string]$text, [string]$key = $text) {
    if ($DriveSaid.ContainsKey($key)) { return }
    $DriveSaid[$key] = $true
    $script:DriveFailed++
    Write-Drive "FAIL: $text"
}
function Step([string]$name, [scriptblock]$do, [scriptblock]$until, [int]$seconds = 15) { $DriveSteps.Enqueue(@{ Name = $name; Do = $do; Until = $until; Seconds = $seconds; Clock = $null; Come = $false }) }

# --- what the steps look at
function Test-DriveScreen([string]$name) { "$(@($P.Keys | Where-Object { $P[$_].Visible }))" -eq $name }
function Get-DriveDialog { [Windows.Forms.Application]::OpenForms | Where-Object { $_ -ne $form } | Select-Object -First 1 }
function Get-DriveControl([string]$name, $in = $form) {
    $all = @($in.Controls.Find($name, $true) | Where-Object { $_.Visible })
    if ($all.Count -ne 1) { throw "'$name' is there $($all.Count) times" }
    $all[0]
}
function Push-Drive([string]$name, $in = $form) {
    $button = Get-DriveControl $name $in
    if (-not $button.Enabled) { throw "'$name' cannot be pressed" }
    $button.PerformClick()
}
function Send-DriveKey([int]$key) { $d = Get-DriveDialog; [DriveWin]::Key($d.ActiveControl.Handle, $key) }
function Get-DriveFocus { $d = Get-DriveDialog; if ($d -and $d.ActiveControl) { $d.ActiveControl.Name } else { '' } }

# Texts that do not fit, and controls that stick out of what they lie on. Text boxes, lists and labels that shorten their text themselves are left out.
# Measured with a drawing surface, as the text is drawn: without one, TextRenderer.MeasureText says about a tenth more than is needed.
$DriveInk = [Drawing.Graphics]::FromImage((New-Object Drawing.Bitmap 1, 1))
function Get-DriveWide([string]$text, $font) { [Windows.Forms.TextRenderer]::MeasureText($DriveInk, $text, $font, (New-Object Drawing.Size 4000, 200), [Windows.Forms.TextFormatFlags]'NoPadding, NoPrefix, SingleLine').Width }
function Test-DriveFit($in, [string]$where) {
    foreach ($control in $in.Controls) {
        if (-not $control.Visible) { continue }
        $text = $control.Text; $what = "$where, '$($control.Name)'"; $short = if ($text.Length -gt 60) { $text.Substring(0, 60) + '...' } else { $text }
        $need = 0; $have = 0
        if ($control -is [Ps2Ui.Btn]) { $need = Get-DriveWide $text $control.Font; $have = $control.Width - (S 28) - 1 }
        elseif ($control -is [Ps2Ui.Tile]) { $need = Get-DriveWide $control.Big $control.BigFont; $have = $control.Width - (S 72) - 1 }
        elseif ($control -is [Ps2Ui.Toggle]) { $need = Get-DriveWide $text $control.Font; $have = if ($control.Stacked) { $control.Width } else { $control.Width - (S 59) } }
        elseif ($text -and ($control -is [Windows.Forms.Label] -or $control -is [Windows.Forms.ButtonBase]) -and -not $control.AutoEllipsis) {
            $size = [Windows.Forms.TextRenderer]::MeasureText($DriveInk, $text, $control.Font, (New-Object Drawing.Size($control.Width, 9999)), [Windows.Forms.TextFormatFlags]'WordBreak, NoPrefix')
            $need = $size.Width; $have = $control.Width
            # Windows leaves out a last line that lacks a single pixel, but always draws the first one.
            if ($size.Height -gt $control.Height -and $size.Height -gt 1.5 * $control.Font.Height) { Write-DriveFail "${what}: the text needs $($size.Height) pixels in height and has $($control.Height): $short" "$($control.Name) $short" }
        }
        # Two texts the check above cannot see: the file formats under "No disc image chosen yet" shorten themselves when too long, and the
        # button in a game's row carries a count that grows with play.
        if ($control.Name -eq 'filePath' -and $text.StartsWith('An .iso') -and ($wide = Get-DriveWide $text $control.Font) -gt $control.Width - (S 8)) {
            Write-DriveFail "${what}: the file formats need $wide pixels in one line and have $($control.Width - (S 8))" 'filePath formats'
        }
        if ($control.Name -like 'Faster-*' -and ($wide = Get-DriveWide 'Make faster (9999)' $control.Font) -gt $have) {
            Write-DriveFail "${what}: 'Make faster (9999)' needs $wide pixels and the button has $have" 'Faster count'
        }
        if ($need -gt $have) { Write-DriveFail "${what}: the text needs $need pixels in width and has ${have}: $short" "$($control.Name) $short" }
        $scrolls = $in -is [Ps2Ui.ScrollView] -or $in -is [Ps2Ui.Clear] -or ($in -is [Windows.Forms.ScrollableControl] -and $in.AutoScroll)
        if (-not $scrolls -and ($control.Left -lt -1 -or $control.Top -lt -1 -or $control.Right -gt $in.ClientSize.Width + 1 -or $control.Bottom -gt $in.ClientSize.Height + 1)) {
            Write-DriveFail "$what sticks out: $($control.Bounds) in $($in.ClientSize)" "$($control.Name) out"
        }
        # A label is see-through, but it paints the page behind it over whatever lies below it.
        if ($control -is [Windows.Forms.ButtonBase]) {
            foreach ($above in $in.Controls) {
                if ($above -eq $control) { break }   # the first ones lie on top
                $both = [Drawing.Rectangle]::Intersect($above.Bounds, $control.Bounds)
                if ($above.Visible -and $both.Width -gt 2 -and $both.Height -gt 2) { Write-DriveFail "$what is covered by '$($above.Name)', $($both.Width) x $($both.Height) pixels" "$($control.Name) under $($above.Name)" }
            }
        }
        if ($control -isnot [Windows.Forms.TextBoxBase]) { Test-DriveFit $control $where }
    }
}

# Errors the app caught (they stay in $Error). Files that are not there yet are normal, and so is what a command says that the app started with
# -ErrorAction SilentlyContinue; everything else is a mistake somewhere.
function Test-DriveErrors([string]$where) {
    foreach ($e in @($Error)) {
        $record = if ($e -is [Management.Automation.ErrorRecord]) { $e } elseif ($e -is [Management.Automation.RuntimeException]) { $e.ErrorRecord } else { $null }
        if ($record -and "$($record.CategoryInfo.Category)" -eq 'ObjectNotFound' -and $record.Exception -is [Management.Automation.ItemNotFoundException]) { continue }
        if ($record -and $record.InvocationInfo -and $record.InvocationInfo.MyCommand -is [Management.Automation.CmdletInfo] -and $record.InvocationInfo.Line -match 'SilentlyContinue') { continue }
        Write-DriveFail "$where, an error: $e$(if ($record) { ' ' + $record.ScriptStackTrace })"
    }
    $Error.Clear()
}
function Test-DriveEverywhere([string]$where) {
    foreach ($box in [DriveWin]::Boxes()) { Write-DriveFail "$where, a message box: $box" }
    Test-DriveErrors $where
}

function Stop-Drive {
    $script:DriveEnded = $true
    $top = if (Get-DriveDialog) { Get-DriveDialog } else { $form }
    try { [DriveWin]::Shot($top.Handle, (Join-Path $DriveOut 'the-end.png')) } catch { }
    $build = $State.Build
    if ($build -and $build.Child) { Stop-Child $build.Child }
    Write-Drive 'the app has ended'
    [Environment]::Exit(1)
}

function Invoke-Drive {
    if ($DriveEnded) { return }
    $step = $DriveNow
    if (-not $step) {
        if ($DriveSteps.Count -eq 0) { return }
        $step = $DriveSteps.Dequeue()
        $script:DriveNow = $step
        $script:DriveCount++
        $step.Clock = [Diagnostics.Stopwatch]::StartNew()
        # What is pressed can open a dialog and come back only when a later step has closed it.
        try { & $step.Do } catch { Write-DriveFail "$($step.Name): $_ $($_.ScriptStackTrace)"; Stop-Drive }
        return
    }
    try {
        if ($step.Come) {   # one tick later, so that it is painted
            $script:DriveNow = $null
            $top = if (Get-DriveDialog) { Get-DriveDialog } else { $form }
            $top.Refresh()
            [DriveWin]::Shot($top.Handle, (Join-Path $DriveOut ('{0:00}-{1}.png' -f $DriveCount, ($step.Name -replace '[^A-Za-z0-9]+', '-'))))
            Test-DriveFit $top $step.Name
            Test-DriveEverywhere $step.Name
            Write-Drive "ok: $($step.Name)"
        }
        elseif (& $step.Until) { $step.Come = $true }
        elseif ($step.Clock.Elapsed.TotalSeconds -gt $step.Seconds) {
            Test-DriveEverywhere $step.Name
            $status = if (Test-DriveScreen 'build') { ", '$($U.status.Text)'" } else { '' }
            Write-DriveFail "$($step.Name): did not come in $($step.Seconds) s. On screen: $(@($P.Keys | Where-Object { $P[$_].Visible }))$status$(if (Get-DriveDialog) { ', and a dialog' })"
            Stop-Drive
        }
    } catch { Write-DriveFail "$($step.Name): $_ $($_.ScriptStackTrace)"; Stop-Drive }
}

# --- the way through the app
Step 'the start' {} { (Test-DriveScreen 'welcome') -and $form.Visible } 30
Step 'the games' {
    if ([Math]::Abs($L - [double]$env:PS2APP_TEST_DPI / 96) -gt 0.01) { Write-DriveFail "the screen is too small for $env:PS2APP_TEST_DPI dpi: the app shrank its window ($($area.Width) x $($area.Height) are free)" }
    if ($form.ActiveControl -ne $U.start) { Write-DriveFail 'the focus is not on Add a game' }
} { (Get-DriveControl 'Play-demo-one') -and (Get-DriveControl 'Play-demo-two') -and (Get-DriveControl 'Faster-demo-two') }
# (which one is chosen at first does not matter)
foreach ($DriveTile in @('TileClassic', 'classic'), @('TileNew', 'new'), @('TileClassic', 'classic')) {
    Step "the renderer $($DriveTile[1])" ([scriptblock]::Create("Push-Drive '$($DriveTile[0])'")) ([scriptblock]::Create(
        "(Get-RendererChoice) -eq '$($DriveTile[1])' -and (Get-RendererState 'demo-one', 'demo-two') -eq '$($DriveTile[1])' -and (Get-DriveControl '$($DriveTile[0])').Chosen -and (Get-DriveControl 'NewRenderer-demo-one').Checked -eq ('$($DriveTile[1])' -eq 'new')"))
}
Step 'customize' { Push-Drive 'Customize-demo-one' } { (Test-DriveScreen 'customize') -and $U.custTitle.Text -match 'demo-one' }
Step 'customize, extras' { Push-Drive 'CustExtrasBtn' } { (Test-DriveScreen 'patches') -and (Get-DriveControl 'LookForPatches').Enabled }
Step 'back from the extras' { Push-Drive 'PatchesDone' } { Test-DriveScreen 'customize' }
Step 'the extras again' { Push-Drive 'CustExtrasBtn' } { Test-DriveScreen 'patches' }
Step 'and back with Esc' { [DriveWin]::Key($U.patchesDone.Handle, 27) } { Test-DriveScreen 'customize' }
Step 'customize, textures' { Push-Drive 'CustTexBtn' } { (Test-DriveScreen 'texpack') -and (Get-DriveControl 'TexChooseFolder').Enabled }
Step 'back from the textures' { Push-Drive 'TexDone' } { Test-DriveScreen 'customize' }
Step 'back to the start' { Push-Drive 'CustBack' } { Test-DriveScreen 'welcome' }
Step 'a built game' { Show-Ready 'demo-two' 'demo-two is built. Play opens the game in its own window; close that window to stop it.' } { (Test-DriveScreen 'done') -and (Get-DriveControl 'MakeShortcut').Enabled -and (Get-DriveControl 'MakeFaster').Enabled }
Step 'change its extras' { Push-Drive 'ChangeExtras' } { Test-DriveScreen 'patches' }
Step 'the built game to build again' { Push-Drive 'PatchesDone' } { (Test-DriveScreen 'choose') -and $U.name.Text -eq 'demo-two' -and $U.chooseSub.Text -match 'demo-two' -and $U.build.Enabled }
Step 'my games' { Push-Drive 'Back' } { Test-DriveScreen 'welcome' }

Step 'add a game' { Push-Drive 'Start' } {
    if (-not (Test-DriveScreen 'choose')) { return $false }
    if ($State.Image -or $U.name.Text -or $U.build.Enabled) { Write-DriveFail "add a game: it still shows the game that was open before, '$($U.name.Text)'" }
    $true
}
Step 'a file that is no disc' { Set-Image (Join-Path $Root 'isos\not-a-disc.iso') } { $U.imageError.Text -match 'does not look like' -and -not $U.build.Enabled }
Step 'an image' { Set-Image (Join-Path $Root 'isos\damaged.iso') } { $U.name.Text -eq 'damaged' -and -not $U.imageError.Text -and $U.build.Enabled }
Step 'the extras' { Push-Drive 'Patches' } { Test-DriveScreen 'patches' }
Step 'back to the image' { Push-Drive 'PatchesDone' } { (Test-DriveScreen 'choose') -and $U.name.Text -eq 'damaged' }
Step 'to the start with an image' { Push-Drive 'Back' } { Test-DriveScreen 'welcome' }
Step 'the image is kept' { Push-Drive 'Start' } { (Test-DriveScreen 'choose') -and $U.name.Text -eq 'damaged' -and $U.build.Enabled }
Step 'the texture pack' { Push-Drive 'ChooseTexPack' } { Test-DriveScreen 'texpack' }
Step 'back to the image again' { Push-Drive 'TexDone' } { (Test-DriveScreen 'choose') -and $U.build.Enabled }

# Smart App Control "on": the question before a build
Step 'Smart App Control asks' { function script:Get-SmartAppControlState { 1 }; Push-Drive 'Build' } { (Get-DriveFocus) -eq 'sacOpen' }
Step 'Tab to Build anyway' { Send-DriveKey 9 } { (Get-DriveFocus) -eq 'sacAnyway' }
Step 'Tab to Cancel' { Send-DriveKey 9 } { (Get-DriveFocus) -eq 'sacCancel' }
Step 'Tab to the first button' { Send-DriveKey 9 } { (Get-DriveFocus) -eq 'sacOpen' }
Step 'Enter opens the settings' { Send-DriveKey 13 } { -not (Get-DriveDialog) -and (Test-DriveScreen 'choose') -and "$DriveOpened" -eq 'windowsdefender://smartapp/' }
Step 'it asks again' { Push-Drive 'Build' } { (Get-DriveFocus) -eq 'sacOpen' }
Step 'Esc stays' { Send-DriveKey 27 } { -not (Get-DriveDialog) -and (Test-DriveScreen 'choose') }
Step 'it asks a third time' { Push-Drive 'Build' } { (Get-DriveFocus) -eq 'sacOpen' }
Step 'Cancel stays' { Push-Drive 'sacCancel' (Get-DriveDialog) } { -not (Get-DriveDialog) -and (Test-DriveScreen 'choose') }
foreach ($DriveWhen in 'failed', 'game') {
    Step "Windows blocked it, $DriveWhen" ([scriptblock]::Create("Show-SmartAppControlBlocked '$DriveWhen'")) { (Get-DriveFocus) -eq 'sacOpen' }
    Step "closed, $DriveWhen" { Push-Drive 'sacCancel' (Get-DriveDialog) } { -not (Get-DriveDialog) }
}
Step 'it asks a last time' { Push-Drive 'Build' } { (Get-DriveFocus) -eq 'sacOpen' }
Step 'Build anyway' { $script:DriveBuild = $State.Build; Push-Drive 'sacAnyway' (Get-DriveDialog) } {
    -not (Get-DriveDialog) -and (Test-DriveScreen 'build') -and $State.Build -ne $DriveBuild -and $U.buildTitle.Text -match 'damaged' -and (Get-DriveControl 'Cancel').Enabled }

# the build of the damaged image
$DriveFailedScreen = { (Test-DriveScreen 'build') -and $State.Build.Failed -and -not $State.Build.Child -and $U.status.Text -match 'the disc image is damaged' -and (Get-DriveControl 'TryAgain').Enabled -and (Get-DriveControl 'BackToChoose').Enabled }
Step 'the failed build' {} $DriveFailedScreen 30
Step 'its details' { Push-Drive 'ShowDetails' } { $U.log.Visible -and $U.log.Text -match 'has no SYSTEM\.CNF' }
Step 'the details again' { Push-Drive 'ShowDetails' } { -not $U.log.Visible }
$DriveReport = { (Test-DriveScreen 'report') -and $U.reportBox.Text.Length -gt 200 -and $U.reportBox.Text -notmatch 'could not be made' -and $State.Report -and (Get-DriveControl 'ReportSend') }
Step 'a report of the failed build' { Push-Drive 'BuildReport' } { (& $DriveReport) -and $U.reportGame.SelectedItem -eq 'damaged' -and $U.reportBox.Text -match 'SYSTEM\.CNF' } 40
Step 'back to the failed build' { Push-Drive 'ReportBack' } $DriveFailedScreen
Step 'Try again' { function script:Get-SmartAppControlState { 0 }; $script:DriveBuild = $State.Build; Push-Drive 'TryAgain' } {
    (Test-DriveScreen 'build') -and $State.Build -ne $DriveBuild -and -not $State.Build.Failed -and $State.Build.Child -and -not $U.retry.Visible }
Step 'failed again' {} { (& $DriveFailedScreen) -and @(Get-Content -LiteralPath (Join-Path $Root 'bash-calls.txt')).Count -eq 2 } 30
Step 'back to the choice' { Push-Drive 'BackToChoose' } { Test-DriveScreen 'choose' }
Step 'back to the games' { Push-Drive 'Back' } { Test-DriveScreen 'welcome' }
Step 'a report' { Push-Drive 'SendReport' } $DriveReport 40
Step 'back from the report' { Push-Drive 'ReportBack' } { Test-DriveScreen 'welcome' }
Step 'closing' { $script:DriveNow = $null; $script:DriveEnded = $true; $DriveTimer.Stop(); $form.Close() } { $true }

# The app sets up how it draws before its first window, so the timer (a window too) starts only when the app waits for the player.
$DriveIdle = [EventHandler] {
    [Windows.Forms.Application]::remove_Idle($DriveIdle)
    Test-DriveErrors 'before the window opened'
    function script:Get-SmartAppControlState { 0 }
    function script:Start-ReportOnline { Write-DriveFail 'the app wanted to send a report'; throw 'nothing is sent from a test' }
    $script:DriveTimer = New-Object Windows.Forms.Timer
    $DriveTimer.Interval = 100
    $DriveTimer.Add_Tick({ Invoke-Drive })
    $DriveTimer.Start()
}
[Windows.Forms.Application]::add_Idle($DriveIdle)
# stands in for the real one: the app opens Windows Security, folders and web pages with it
function Start-Process { $script:DriveOpened += "$args" }

$Error.Clear()
. (Join-Path $DriveInside 'app\app.ps1')

Test-DriveEverywhere 'after closing'
if (-not $DriveEnded) { Write-DriveFail "the app closed by itself after $DriveCount steps" }
$DriveLog = Join-Path $GamesDir 'app.log'
if (Test-Path -LiteralPath $DriveLog) {
    foreach ($DriveLine in Get-Content -LiteralPath $DriveLog -Encoding UTF8) { if ($DriveLine -notmatch '^\S+ report shown for the game ') { Write-DriveFail "app.log: $DriveLine" } }
}
Write-Drive 'the app has ended'
exit ([int]($DriveFailed -gt 0))
