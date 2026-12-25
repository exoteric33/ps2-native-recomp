# No downloads: a portable tool that is there but does not start any more is fetched again (a player's report: the app's python
# ended with "Illegal instruction", and every new try stopped at the same place because its marker file said "installed").
# Six small stand-in programs take the tools' places; Install-Tool is replaced by one that writes down its name.
#   powershell -ExecutionPolicy Bypass -File tests\portable_start.ps1      prints "portable start: 0 failed"

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$work = Join-Path ([IO.Path]::GetTempPath()) ("portable-start-" + [guid]::NewGuid().ToString('N').Substring(0, 8))
$failed = 0
function Check([bool]$ok, [string]$message) { if (-not $ok) { $script:failed++; Write-Host "FAIL: $message" } }

. (Join-Path $repo 'scripts\portable.ps1') -Dir $work

# The stand-in prints a line and ends with 0, or ends with the code in the file "code" beside it.
$source = 'using System; using System.IO; class P { static int Main() { string f = Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "code");' +
          ' if (File.Exists(f)) return int.Parse(File.ReadAllText(f)); Console.WriteLine("works"); return 0; } }'
$repairs = $true
$installed = @()
function Install-Tool($tool) {
    $script:installed += $tool.Name
    if ($script:repairs) { Get-ChildItem -LiteralPath (Join-Path $Dir $tool.Name) -Recurse -Filter code | Remove-Item }
}

try {
    New-Item -ItemType Directory -Path $work | Out-Null
    $standIn = Join-Path $work 'standin.exe'
    Add-Type -TypeDefinition $source -OutputAssembly $standIn -OutputType ConsoleApplication
    foreach ($tool in $tools) {
        foreach ($file in $tool.Probe, $tool.Runs[0]) {
            $to = Join-Path (Join-Path $work $tool.Name) $file
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $to) | Out-Null
            Copy-Item -LiteralPath $standIn -Destination $to -Force
        }
        Set-Content -LiteralPath (Marker $tool) -Value (Stamp $tool) -Encoding ASCII
    }
    $crash = Join-Path $work 'python\code'

    # 1. everything works: nothing is fetched
    Main
    Check ($installed.Count -eq 0) "all work: fetched $installed"

    # 2. python crashes with an illegal instruction: python alone is fetched again, and then all is well
    Set-Content -LiteralPath $crash -Value '-1073741795' -Encoding ASCII
    try { Main } catch { Check $false "crash: $($_.Exception.Message)" }
    Check (($installed -join ',') -eq 'python') "crash: fetched '$installed'"

    # 3. a new copy does not start either: it stops and names the code
    $installed = @(); $repairs = $false; $message = ''
    Set-Content -LiteralPath $crash -Value '-1073741795' -Encoding ASCII
    try { Main } catch { $message = $_.Exception.Message }
    Check (($installed -join ',') -eq 'python') "still crashing: fetched '$installed'"
    Check ($message -match 'python was unpacked but does not start \(exit code C000001D\)') "still crashing: '$message'"
}
finally {
    if (Test-Path -LiteralPath $work) { Remove-Item -LiteralPath $work -Recurse -Force }
}
Write-Host "portable start: $failed failed"
exit $(if ($failed) { 1 } else { 0 })
