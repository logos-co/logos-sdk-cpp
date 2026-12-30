# tests/windows/run-suite.ps1: the SDK's tests on Windows. It lies in the directory that `.#windows-test-suite`
# builds, beside the programs and their data, and runs there: copy the directory to the Windows machine and
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File run-suite.ps1 [-Out DIR]
#
# One line for each step, "ok" or "FAIL", and at the end PASSED with the number of steps, or FAILED; the exit code says
# the same. A step that is missing is a failure: the build wrote how many there are (data\rows.count). It writes
# only below -Out (a new directory beside it by default), installs nothing and needs no rights.
param([string]$Out = (Join-Path $PSScriptRoot 'out'), [int]$UnitLimit = 900)
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = New-Object System.Text.UTF8Encoding $false
$root = $PSScriptRoot
$bin = Join-Path $root 'bin'; $lib = Join-Path $root 'lib'; $data = Join-Path $root 'data'
New-Item -ItemType Directory -Force $Out | Out-Null
$script:failed = 0; $script:good = 0
function Good([string]$what) { $script:good++; "ok   $what" }
function Bad([string]$what) { $script:failed++; "FAIL $what" }

# Runs a program with its output in files, for at most -Limit seconds; its exit code, or 'no end'.
function Run([string]$name, [string]$program, [string[]]$with = @(), [int]$Limit = 300, [hashtable]$Env = @{}) {
    foreach ($k in $Env.Keys) { [Environment]::SetEnvironmentVariable($k, $Env[$k]) }
    $o = Join-Path $Out "$name.out.txt"; $e = Join-Path $Out "$name.err.txt"
    $a = @{ FilePath = $program; PassThru = $true; NoNewWindow = $true; RedirectStandardOutput = $o; RedirectStandardError = $e; WorkingDirectory = $Out }
    if ($with.Count -gt 0) { $a.ArgumentList = @($with | ForEach-Object { if ($_ -match '\s') { "`"$_`"" } else { $_ } }) }
    $p = Start-Process @a
    $null = $p.Handle  # else the exit code is lost
    $ended = $p.WaitForExit($Limit * 1000)
    if (-not $ended) { $p.Kill(); $p.WaitForExit() }
    foreach ($k in $Env.Keys) { [Environment]::SetEnvironmentVariable($k, $null) }
    if ($ended) { $p.ExitCode } else { 'no end' }
}
function Text([string]$path) { if (Test-Path $path) { ([IO.File]::ReadAllText($path)) -replace "`r`n", "`n" } else { '' } }
function Lines([string]$name) { (Text (Join-Path $Out "$name.out.txt")).TrimEnd("`n") -split "`n" }
function Errors([string]$name) { (Text (Join-Path $Out "$name.err.txt")).TrimEnd("`n") -split "`n" | Where-Object { $_ } }

# A step that is one program: its last line when it ends with 0, else everything that it said.
function Step([string]$name, [string]$program, [string[]]$with = @(), [int]$Limit = 300) {
    $code = Run $name $program $with $Limit
    if ($code -is [int] -and $code -eq 0) { Good ("$name`: $(@(Lines $name)[-1])" -replace ': $', ''); return }
    Lines $name | Select-Object -Last 40 | ForEach-Object { "     $_" }
    Errors $name | Select-Object -Last 40 | ForEach-Object { "     $_" }
    if ($code -is [int]) { $code = '0x{0:X8}' -f $code }
    Bad "$name ($code)"
}

$os = [Environment]::OSVersion.Version
"== $(Get-Content (Join-Path $data 'compiler.txt')), Windows $os, code page $([Text.Encoding]::Default.CodePage)"

# 1. The unit suites, with exceptions and without. Each test's name is in the error file as it begins, so a run
#    that does not end shows where it is.
foreach ($v in 'unit', 'unit-noexc') {
    $code = Run $v (Join-Path $bin "$v.exe") @() $UnitLimit @{ CHECK_PROGRESS = '1' }
    if ($code -is [int] -and $code -eq 0) { Good "$v`: $(@(Lines $v)[-1])"; continue }
    Lines $v | Select-Object -Last 60 | ForEach-Object { "     $_" }
    $last = @(Errors $v | Where-Object { $_ -match '^     test ' })[-1] -replace '^     test ', ''
    if ($code -is [int]) { $code = '0x{0:X8}' -f $code }
    Bad "$v ($code), the last test that began: $last"
}

# 2. The oracle's vectors; the differential run against the Nim kit's decoder and its validators.
Step 'oracle' (Join-Path $bin 'oracle.exe') @((Join-Path $data 'vectors.tsv'), (Get-Content (Join-Path $data 'vectors.count')))
$code = Run 'diff_verdict' (Join-Path $bin 'diff_verdict.exe') @((Join-Path $data 'corpus.hex'), (Join-Path $Out 'verdicts.txt'))
if ($code -ne 0) { Bad "differential: a decoded input did not re-encode ($code)" }
elseif (-not (Text (Join-Path $data 'nim-verdicts.txt'))) { Bad "differential: the Nim kit's verdicts are missing" }
elseif ((Text (Join-Path $Out 'verdicts.txt')) -ceq (Text (Join-Path $data 'nim-verdicts.txt'))) {
    Good "differential: $(@(Get-Content (Join-Path $data 'corpus.hex')).Count) inputs x 3 option sets, verdicts and offsets equal to the Nim kit's"
}
else { Bad "differential: verdicts differ from the Nim kit's" }
Step 'schema' (Join-Path $bin 'schema_check.exe') @('check', (Join-Path $data 'schema-corpus.tsv'), (Join-Path $data 'schema-verdicts.txt'))
Step 'renders' (Join-Path $bin 'link.exe')
Step 'marked' (Join-Path $bin 'marked_call.exe')
Step 'windows-first' (Join-Path $bin 'windows_first.exe')
Step 'host-bridge' (Join-Path $bin 'host_bridge.exe')

# 3. The layout of the C interface: this C compiler, this C++ compiler and Linux's agree.
$null = Run 'layout_c' (Join-Path $bin 'probe_c.exe'); $null = Run 'layout_cpp' (Join-Path $bin 'probe_cpp.exe')
$c = Text (Join-Path $Out 'layout_c.out.txt'); $cpp = Text (Join-Path $Out 'layout_cpp.out.txt')
$fields = ([regex]::Matches($c, '(?m)^field ')).Count
if ($fields -gt 0 -and $c -ceq $cpp) { Good "layout: C and C++ agree on $fields fields" } else { Bad 'layout: C and C++ differ' }
if ($c -ceq (Text (Join-Path $data 'layout-linux.txt'))) { Good "layout equal to Linux's" } else { Bad "layout differs from Linux's" }

# 4. The libraries, through their C interface: the probe's three copies, with exceptions and without; the provider
#    test with the kit's vectors; two modules and a library with the shared C++ runtime in one process; and
#    each of the other modules loaded, started, called and ended.
foreach ($v in 'exc', 'noexc') {
    Step "probe-$v" (Join-Path $bin 'host.exe') @('a', 'b', 'c' | ForEach-Object { Join-Path $lib "probe-$v\libc1probe_$_.dll" })
}
foreach ($v in 'exc', 'noexc') {
    $m = Join-Path $lib "modules-$v"
    Step "provider-$v" (Join-Path $bin 'test_provider.exe') @("$m\shared\libmeter_module.dll", "$m\shared\libtuner_module.dll", (Join-Path $data 'vectors.cbor'))
    foreach ($pair in @('shared\libmeter_module.dll', 'meter_module', 'shared\libsensor_module.dll', 'sensor_module'),
        @('confined\libconform_probe_module.dll', 'conform_probe_module', 'shared\libmeter_module.dll', 'meter_module')) {
        $name = "coload-$v-$($pair[1])"
        $code = Run $name (Join-Path $bin 'test_coload.exe') @((Join-Path $bin 'shared_cpp_preload.dll'), "$m\$($pair[0])", $pair[1], "$m\$($pair[2])", $pair[3])
        $passed = @(Lines $name | Where-Object { $_ -match '^\[PASS\]' }).Count
        if ($code -eq 0 -and $passed -eq 2) { Good "$name`: with $($pair[3]) and a shared C++ runtime, both orders" }
        else { Lines $name; Errors $name; Bad "$name ($code)" }
    }
    foreach ($f in Get-ChildItem $m -Recurse -Filter *.dll | Sort-Object FullName) {
        $module = $f.BaseName -replace '^lib', ''
        if ($module -eq 'tuner_module') { continue }  # it needs a configuration, which the provider test gives it
        $with = @('--one', $f.FullName, $module)
        if ($module -eq 'idle_module') { $with[0] = '--one-idle' }
        if ($module -eq 'watch_module' -and $f.Directory.Name -eq 'shared') {  # it reads its commands from its state directory
            $state = Join-Path $Out "watch-$v"; New-Item -ItemType Directory -Force $state | Out-Null
            $code = Run "watch-commands-$v" (Join-Path $bin 'watch_commands.exe')
            if ($code -ne 0) { Bad "watch-commands-$v ($code)" }
            Copy-Item (Join-Path $Out "watch-commands-$v.out.txt") (Join-Path $state 'watch.cmd')
            $with += $state
        }
        Step "one-$v-$($f.Directory.Name)-$module" (Join-Path $bin 'test_coload.exe') $with
    }
}
foreach ($module in 'conform_probe_module', 'sensor_module') {  # the confined ones have a thread of their own
    $copies = Join-Path $Out "copies-$module"; New-Item -ItemType Directory -Force $copies | Out-Null
    Step "rounds-$module" (Join-Path $bin 'test_coload.exe') @('--rounds', '100', (Join-Path $lib "modules-exc\confined\lib$module.dll"), $module, $copies)
    Remove-Item -Recurse -Force $copies
}
Step 'one-template' (Join-Path $bin 'test_coload.exe') @('--one', (Join-Path $lib 'libgreeter_module.dll'), 'greeter_module')

$expected = [int](Get-Content (Join-Path $data 'rows.count'))
if ($script:good + $script:failed -ne $expected) { Bad "$($script:good + $script:failed) steps of $expected" }
if ($script:failed -eq 0) { "PASSED suite: $($script:good) steps"; exit 0 }
"FAILED suite: $($script:failed) step(s)"; exit 1
