param([int]$Port = 50707)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$run = Join-Path $root 'out\team-checks'
New-Item -ItemType Directory -Path $run -Force | Out-Null
$script:results = [System.Collections.Generic.List[string]]::new()
$script:events = [System.Collections.Generic.List[string]]::new()

function Check($name, [bool]$ok, $detail) {
    $state = if ($ok) { 'PASS' } else { 'FAIL' }
    $script:results.Add("$state $name :: $detail")
    if (-not $ok) { throw "Failed: $name :: $detail" }
}
function ReadClientLine($c) {
    $t = $c.Process.StandardOutput.ReadLineAsync()
    if (-not $t.Wait(10000)) { throw "Client stdout timeout: $($c.Id)" }
    if ($null -eq $t.Result) { throw "Client stdout closed: $($c.Id)" }
    return [string]$t.Result
}
function ReadClientReply($c) {
    for ($i=0; $i -lt 50; $i++) {
        $line = ReadClientLine $c
        if ($line.StartsWith('>> RES;')) { return $line }
    }
    throw "No RES from client $($c.Id)"
}
function StartClient($id) {
    $psi = [Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = Join-Path $root 'out\client.exe'
    $psi.Arguments = "--port $Port --id $id"
    $psi.WorkingDirectory = $run
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardInput = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $p = [Diagnostics.Process]::new()
    $p.StartInfo = $psi
    [void]$p.Start()
    $c = [pscustomobject]@{ Id=$id; Process=$p; Pid=$p.Id }
    $hello = $null
    for ($i=0; $i -lt 20; $i++) {
        $line = ReadClientLine $c
        if ($line.StartsWith('>> RES;')) { $hello = $line; break }
    }
    if ($hello -notmatch 'RES;1;OK;CONNECTED') { throw ("HELLO failed for " + $id + ": " + $hello) }
    return $c
}
function ClientCommand($c, $cmd) {
    $c.Process.StandardInput.WriteLine($cmd)
    $c.Process.StandardInput.Flush()
    return ReadClientReply $c
}
function StopClient($c) {
    if ($c -and -not $c.Process.HasExited) {
        $r = ClientCommand $c 'QUIT'
        if ($r -notmatch 'OK;BYE') { throw "QUIT failed: $r" }
        if (-not $c.Process.WaitForExit(3000)) { throw "Client did not exit: $($c.Id)" }
    }
}
function NewRaw($id) {
    $tcp = [Net.Sockets.TcpClient]::new()
    $tcp.Connect([Net.IPAddress]::Loopback, $Port)
    $s = $tcp.GetStream()
    $r = [IO.StreamReader]::new($s,[Text.Encoding]::ASCII,$false,1024,$true)
    $w = [IO.StreamWriter]::new($s,[Text.Encoding]::ASCII,1024,$true)
    $w.NewLine = [string][char]10
    $w.AutoFlush = $true
    $c = [pscustomobject]@{Id=$id;Tcp=$tcp;Reader=$r;Writer=$w;Next=1}
    $rid = $c.Next++
    $w.WriteLine("REQ;$rid;$id;HELLO")
    $hello = $r.ReadLine()
    if ($hello -ne "RES;$rid;OK;CONNECTED") { throw "Raw HELLO failed: $hello" }
    return $c
}
function RawSend($c,$op,[string[]]$fields) {
    $rid = $c.Next++
    $frame = "REQ;$rid;$($c.Id);$op"
    foreach ($arg in $fields) { $frame += ";$arg" }
    $c.Writer.WriteLine($frame)
    return $rid
}
function RawRead($c,$rid) {
    for ($i=0; $i -lt 100; $i++) {
        $t = $c.Reader.ReadLineAsync()
        if (-not $t.Wait(12000)) { throw "Raw timeout: $($c.Id) / $rid" }
        $line = $t.Result
        if ($line.StartsWith("RES;$rid;")) { return $line }
        if ($line.StartsWith('EVT;')) { $script:events.Add($line) }
    }
    throw "No raw reply: $rid"
}
function RawCommand($c,$op,[string[]]$fields) {
    $rid = RawSend $c $op $fields
    return RawRead $c $rid
}
function WarmPipe {
    $p = [IO.Pipes.NamedPipeClientStream]::new('.','Lab7InferenceMetrics',[IO.Pipes.PipeDirection]::InOut)
    try {
        $p.Connect(10000)
        $w = [IO.StreamWriter]::new($p,[Text.Encoding]::ASCII,1024,$true)
        $r = [IO.StreamReader]::new($p,[Text.Encoding]::ASCII,$false,1024,$true)
        $w.NewLine = [string][char]10
        $w.AutoFlush = $true
        $w.WriteLine('PROBE;1;WARMUP;ready')
        if ($r.ReadLine() -ne 'ACK;1;PROBE;ready') { throw 'Aggregator warm-up failed' }
    } finally { $p.Dispose() }
}

$agg=$null; $server=$null; $agg2=$null
$a=$null; $b=$null; $c=$null
$rawA=$null; $rawB=$null; $rawC=$null; $rawB2=$null
try {
    $aggArgs = @{
        FilePath = (Join-Path $root 'out\aggregator.exe')
        WorkingDirectory = $run
        WindowStyle = 'Hidden'
        PassThru = $true
        RedirectStandardOutput = (Join-Path $run 'aggregator.stdout.txt')
        RedirectStandardError = (Join-Path $run 'aggregator.stderr.txt')
    }
    $agg = Start-Process @aggArgs
    $deadline=[DateTime]::UtcNow.AddSeconds(5)
    while ([DateTime]::UtcNow -lt $deadline -and -not (Test-Path (Join-Path $run 'aggregator_journal.csv'))) {
        if ($agg.HasExited) { throw 'Aggregator exited on startup' }
        Start-Sleep -Milliseconds 50
    }
    WarmPipe

    $serverArgs = @{
        FilePath = (Join-Path $root 'out\server.exe')
        ArgumentList = "--port $Port"
        WorkingDirectory = $run
        WindowStyle = 'Hidden'
        PassThru = $true
        RedirectStandardOutput = (Join-Path $run 'server.stdout.txt')
        RedirectStandardError = (Join-Path $run 'server.stderr.txt')
    }
    $server = Start-Process @serverArgs
    $ready=$false; $deadline=[DateTime]::UtcNow.AddSeconds(10)
    while ([DateTime]::UtcNow -lt $deadline -and -not $ready) {
        $probe=[Net.Sockets.TcpClient]::new()
        try { $probe.Connect([Net.IPAddress]::Loopback,$Port); $ready=$true }
        catch { Start-Sleep -Milliseconds 50 }
        finally { $probe.Dispose() }
    }
    if (-not $ready) { throw 'MetricsServer did not listen' }

    # T1: five application process IDs, including three independent clients.
    $a=StartClient 'A'; $b=StartClient 'B'; $c=StartClient 'C'
    $pids=@($agg.Id,$server.Id,$a.Pid,$b.Pid,$c.Pid)|Select-Object -Unique
    Check 'T1 PIDs' ($pids.Count -eq 5) ($pids -join ',')
    $r=ClientCommand $a 'PROBE t1-A'; Check 'T1 A PROBE' ($r.EndsWith(';OK;t1-A')) $r
    $r=ClientCommand $b 'PROBE t1-B'; Check 'T1 B PROBE' ($r.EndsWith(';OK;t1-B')) $r
    $r=ClientCommand $c 'PROBE t1-C'; Check 'T1 C PROBE' ($r.EndsWith(';OK;t1-C')) $r
    StopClient $a; StopClient $b; StopClient $c; $a=$null; $b=$null; $c=$null

    $rawA=NewRaw 'A'; $rawB=NewRaw 'B'; $rawC=NewRaw 'C'
    $r=RawCommand $rawC 'SUB_ALERT' @('ALL'); Check 'T2 subscribe' ($r -match 'OK;SUBSCRIBED;ALL') $r
    $r=RawCommand $rawA 'OBS' @('E1','M1','100','20','OK'); Check 'T2 E1' ($r -match 'OK;ACCEPTED') $r
    $r=RawCommand $rawA 'OBS' @('E2','M1','300','40','OK'); Check 'T2 E2' ($r -match 'OK;ACCEPTED') $r
    $r=RawCommand $rawB 'OBS' @('E3','M1','500','0','ERR'); Check 'T2 E3' ($r -match 'OK;ACCEPTED') $r
    $r=RawCommand $rawB 'OBS' @('E5','M2','400','70','OK'); Check 'T2 E5' ($r -match 'OK;ACCEPTED') $r
    $r=RawCommand $rawC 'OBS' @('E4','M2','200','30','OK'); Check 'T2 E4' ($r -match 'OK;ACCEPTED') $r
    $m1=RawCommand $rawA 'STATS' @('M1'); $m2=RawCommand $rawA 'STATS' @('M2')
    Check 'T2 M1 totals' ($m1 -match 'M1;total=3;ok=2;err=1;mean_ms=200;tokens=60') $m1
    Check 'T2 M2 totals' ($m2 -match 'M2;total=2;ok=2;err=0;mean_ms=300;tokens=100') $m2
    $events=@($script:events|Sort-Object -Unique)
    Check 'T2 exactly two SLOW events' (($events.Count -eq 2)-and($events -contains 'EVT;SLOW;E2;M1;300')-and($events -contains 'EVT;SLOW;E5;M2;400')) ($events -join ', ')

    # T4 checks errors and verifies that the same valid session continues working.
    $r=RawCommand $rawA 'OBS' @('E2','M1','300','40','OK'); Check 'T4 duplicate' ($r -match 'ERR;DUPLICATE') $r
    $r=RawCommand $rawA 'OBS' @('E6','M1','-1','10','OK'); Check 'T4 invalid ms' ($r -match 'ERR;BAD_REQUEST') $r
    $r=RawCommand $rawA 'NOPE' @(); Check 'T4 unknown operation' ($r -match 'ERR;UNKNOWN_OP') $r
    $r=RawCommand $rawA 'STATS' @('M9'); Check 'T4 unknown model' ($r -match 'ERR;NOT_FOUND') $r
    $r=RawCommand $rawA 'PROBE' @('valid-after-errors'); Check 'T4 session valid' ($r -match 'OK;valid-after-errors') $r

    # T3 sends on A/B/C before collecting any response.
    $iA=RawSend $rawA 'PROBE' @('concurrent-A')
    $iB=RawSend $rawB 'PROBE' @('concurrent-B')
    $iC=RawSend $rawC 'STATS' @('M1')
    $rA=RawRead $rawA $iA; $rB=RawRead $rawB $iB; $rC=RawRead $rawC $iC
    Check 'T3 simultaneous requests' (($rA -match 'OK;concurrent-A')-and($rB -match 'OK;concurrent-B')-and($rC -match 'M1;total=3;ok=2;err=1')) "$rA | $rB | $rC"

    # T5 closes B without QUIT and waits for server-journal confirmation.
    $rawB.Tcp.Dispose(); $rawB=$null
    $seen=$false; $serverJournal=Join-Path $run 'server_journal.csv'; $deadline=[DateTime]::UtcNow.AddSeconds(5)
    while ([DateTime]::UtcNow -lt $deadline -and -not $seen) {
        if (Test-Path $serverJournal) { $seen=Select-String -LiteralPath $serverJournal -Pattern ',"B","0","DISCONNECT","CLOSED"' -Quiet }
        if (-not $seen) { Start-Sleep -Milliseconds 50 }
    }
    Check 'T5 disconnect cleanup' $seen 'B EOF was journaled'
    $rawB2=NewRaw 'B'
    $r=RawCommand $rawB2 'PROBE' @('reconnected-B'); Check 'T5 ID reusable' ($r -match 'OK;reconnected-B') $r
    $r=RawCommand $rawC 'PROBE' @('C-still-live'); Check 'T5 C still live' ($r -match 'OK;C-still-live') $r

    # T6 terminates only our helper and requires a bounded HELPER_ERROR.
    Stop-Process -Id $agg.Id -Force
    $watch=[Diagnostics.Stopwatch]::StartNew(); $r=RawCommand $rawA 'PROBE' @('helper-crash'); $watch.Stop()
    Check 'T6 helper failure bounded' (($r -match 'ERR;HELPER_ERROR')-and($watch.ElapsedMilliseconds -lt 10000)) "$r in $($watch.ElapsedMilliseconds) ms"

    $restartArgs = @{
        FilePath = (Join-Path $root 'out\aggregator.exe')
        ArgumentList = '--metrics inference_metrics_restart.csv --journal aggregator_journal_restart.csv'
        WorkingDirectory = $run
        WindowStyle = 'Hidden'
        PassThru = $true
        RedirectStandardOutput = (Join-Path $run 'aggregator-restart.stdout.txt')
        RedirectStandardError = (Join-Path $run 'aggregator-restart.stderr.txt')
    }
    $agg2=Start-Process @restartArgs
    $deadline=[DateTime]::UtcNow.AddSeconds(5)
    while ([DateTime]::UtcNow -lt $deadline -and -not (Test-Path (Join-Path $run 'aggregator_journal_restart.csv'))) {
        if ($agg2.HasExited) { throw 'Restarted Aggregator exited' }
        Start-Sleep -Milliseconds 50
    }
    WarmPipe
    $r=RawCommand $rawA 'PROBE' @('helper-recovered'); Check 'T6 helper recovers' ($r -match 'OK;helper-recovered') $r

    foreach ($client in @($rawA,$rawB2,$rawC)) {
        $r=RawCommand $client 'QUIT' @()
        Check "QUIT $($client.Id)" ($r -match 'OK;BYE') $r
        $client.Tcp.Dispose()
    }

    $signalSource=@'
using System.Runtime.InteropServices;
public static class ConsoleSignal {
 [DllImport("kernel32.dll",SetLastError=true)] public static extern bool AttachConsole(uint pid);
 [DllImport("kernel32.dll",SetLastError=true)] public static extern bool FreeConsole();
 [DllImport("kernel32.dll",SetLastError=true)] public static extern bool GenerateConsoleCtrlEvent(uint eventType,uint group);
 [DllImport("kernel32.dll",SetLastError=true)] public static extern bool SetConsoleCtrlHandler(System.IntPtr handler,bool add);
}
'@
    Add-Type -TypeDefinition $signalSource -ErrorAction SilentlyContinue
    [void][ConsoleSignal]::SetConsoleCtrlHandler([IntPtr]::Zero,$true)
    [void][ConsoleSignal]::FreeConsole()
    $attached=[ConsoleSignal]::AttachConsole([uint32]$server.Id); $sent=$false
    if ($attached) { $sent=[ConsoleSignal]::GenerateConsoleCtrlEvent(0,0); Start-Sleep -Milliseconds 100; [void][ConsoleSignal]::FreeConsole() }
    [void][ConsoleSignal]::SetConsoleCtrlHandler([IntPtr]::Zero,$false)
    $serverStopped=$server.WaitForExit(5000); if (-not $serverStopped -and -not $server.HasExited) { Stop-Process -Id $server.Id -Force }
    $helperStopped=$agg2.WaitForExit(5000); if (-not $helperStopped -and -not $agg2.HasExited) { Stop-Process -Id $agg2.Id -Force }
    $script:results.Add("INFO shutdown :: attach=$attached signal=$sent server=$serverStopped helper=$helperStopped")
    Check 'Graceful shutdown' ($attached -and $sent -and $serverStopped -and $helperStopped) 'server and Aggregator exited after Ctrl+C/SHUTDOWN'
    $script:results.Add("INFO process_ids :: server=$($server.Id); aggregators=$($agg.Id),$($agg2.Id); test_clients=$($rawA.Id),$($rawB2.Id),$($rawC.Id)")
}
catch {
    $script:results.Add("ERROR $($_.Exception.Message)")
    throw
}
finally {
    foreach ($client in @($a,$b,$c)) { if ($client -and -not $client.Process.HasExited) { Stop-Process -Id $client.Process.Id -Force } }
    foreach ($client in @($rawA,$rawB,$rawC,$rawB2)) { if ($client -and $client.Tcp) { $client.Tcp.Dispose() } }
    foreach ($process in @($server,$agg,$agg2)) { if ($process -and -not $process.HasExited) { Stop-Process -Id $process.Id -Force } }
    $script:results | Set-Content -LiteralPath (Join-Path $run 'verification.txt') -Encoding utf8
}
$script:results
$journalFiles=@((Join-Path $run 'server_journal.csv'),(Join-Path $run 'aggregator_journal.csv'),(Join-Path $run 'aggregator_journal_restart.csv'))
$rows=@()
foreach ($file in $journalFiles) { if (Test-Path $file) { $rows += Import-Csv -LiteralPath $file } }
if ($rows.Count -gt 0) { $rows | Sort-Object timestamp | Export-Csv -LiteralPath (Join-Path $run 'journal.csv') -NoTypeInformation -Encoding utf8 }

