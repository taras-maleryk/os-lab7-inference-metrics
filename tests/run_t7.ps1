param([int[]]$ClientCounts = @(1,5,10), [int]$BasePort = 50800)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$outRoot = Join-Path $root 'out\t7'
New-Item -ItemType Directory -Path $outRoot -Force | Out-Null
$script:results = [System.Collections.Generic.List[object]]::new()
$signalSource = @'
using System.Runtime.InteropServices;
public static class T7ConsoleSignal {
 [DllImport("kernel32.dll",SetLastError=true)] public static extern bool AttachConsole(uint pid);
 [DllImport("kernel32.dll",SetLastError=true)] public static extern bool FreeConsole();
 [DllImport("kernel32.dll",SetLastError=true)] public static extern bool GenerateConsoleCtrlEvent(uint eventType,uint group);
 [DllImport("kernel32.dll",SetLastError=true)] public static extern bool SetConsoleCtrlHandler(System.IntPtr handler,bool add);
}
'@
Add-Type -TypeDefinition $signalSource -ErrorAction SilentlyContinue

function WarmPipe {
    $pipe = [IO.Pipes.NamedPipeClientStream]::new('.','Lab7InferenceMetrics',[IO.Pipes.PipeDirection]::InOut)
    try {
        $pipe.Connect(10000)
        $writer = [IO.StreamWriter]::new($pipe,[Text.Encoding]::ASCII,1024,$true)
        $reader = [IO.StreamReader]::new($pipe,[Text.Encoding]::ASCII,$false,1024,$true)
        $writer.NewLine = [string][char]10
        $writer.AutoFlush = $true
        $writer.WriteLine('PROBE;1;T7_WARMUP;ready')
        $reply = $reader.ReadLine()
        if ($reply -ne 'ACK;1;PROBE;ready') { throw "Aggregator warm-up failed: $reply" }
    } finally { $pipe.Dispose() }
}

function StopLabProcesses($server,$aggregator) {
    if ($server -and -not $server.HasExited) {
        [void][T7ConsoleSignal]::SetConsoleCtrlHandler([IntPtr]::Zero,$true)
        [void][T7ConsoleSignal]::FreeConsole()
        $attached = [T7ConsoleSignal]::AttachConsole([uint32]$server.Id)
        $sent = $false
        if ($attached) {
            $sent = [T7ConsoleSignal]::GenerateConsoleCtrlEvent(0,0)
            Start-Sleep -Milliseconds 100
            [void][T7ConsoleSignal]::FreeConsole()
        }
        [void][T7ConsoleSignal]::SetConsoleCtrlHandler([IntPtr]::Zero,$false)
        $serverStopped = $server.WaitForExit(5000)
        if (-not $serverStopped -and -not $server.HasExited) { Stop-Process -Id $server.Id -Force }
        if (-not ($attached -and $sent -and $serverStopped)) {
            throw "MetricsServer did not shut down cleanly: attach=$attached signal=$sent exited=$serverStopped"
        }
        $helperStopped = $aggregator.WaitForExit(5000)
        if (-not $helperStopped -and -not $aggregator.HasExited) { Stop-Process -Id $aggregator.Id -Force }
        if (-not $helperStopped) { throw 'Aggregator did not stop after server SHUTDOWN' }
        return
    }
    foreach ($process in @($server,$aggregator)) {
        if ($process -and -not $process.HasExited) { Stop-Process -Id $process.Id -Force }
    }
}

foreach ($n in $ClientCounts) {
    if ($n -notin @(1,5,10)) { throw "N must be 1, 5, or 10, got $n" }
    $port = $BasePort + $n
    if ($port -lt 1 -or $port -gt 65535) { throw "Invalid port: $port" }
    $run = Join-Path $outRoot "N$n"
    New-Item -ItemType Directory -Path $run -Force | Out-Null
    $aggregator = $null
    $server = $null
    try {
        $aggStart = @{
            FilePath = (Join-Path $root 'out\aggregator.exe')
            WorkingDirectory = $run
            WindowStyle = 'Hidden'
            PassThru = $true
            RedirectStandardOutput = (Join-Path $run 'aggregator.stdout.txt')
            RedirectStandardError = (Join-Path $run 'aggregator.stderr.txt')
        }
        $aggregator = Start-Process @aggStart
        $deadline = [DateTime]::UtcNow.AddSeconds(5)
        while ([DateTime]::UtcNow -lt $deadline -and -not (Test-Path (Join-Path $run 'aggregator_journal.csv'))) {
            if ($aggregator.HasExited) { throw "Aggregator failed for N=$n" }
            Start-Sleep -Milliseconds 50
        }
        WarmPipe

        $serverStart = @{
            FilePath = (Join-Path $root 'out\server.exe')
            ArgumentList = "--port $port"
            WorkingDirectory = $run
            WindowStyle = 'Hidden'
            PassThru = $true
            RedirectStandardOutput = (Join-Path $run 'server.stdout.txt')
            RedirectStandardError = (Join-Path $run 'server.stderr.txt')
        }
        $server = Start-Process @serverStart
        $ready = $false
        $deadline = [DateTime]::UtcNow.AddSeconds(10)
        while ([DateTime]::UtcNow -lt $deadline -and -not $ready) {
            $probe = [Net.Sockets.TcpClient]::new()
            try { $probe.Connect([Net.IPAddress]::Loopback,$port); $ready = $true }
            catch { Start-Sleep -Milliseconds 50 }
            finally { $probe.Dispose() }
        }
        if (-not $ready) { throw "MetricsServer did not listen on $port for N=$n" }

        Push-Location -LiteralPath $run
        try {
            $output = & (Join-Path $root 'out\load_test.exe') --port $port --clients $n 2>&1
            $exitCode = $LASTEXITCODE
        } finally { Pop-Location }
        $output | Set-Content -LiteralPath (Join-Path $run 'load_test.stdout.txt') -Encoding utf8
        if ($exitCode -ne 0) {
            throw ("load_test.exe exited " + $exitCode + " for N=" + $n + ": " + ($output -join [Environment]::NewLine))
        }

        $measurement = Import-Csv -LiteralPath (Join-Path $run 'load_test_results.csv') | Select-Object -Last 1
        $expected = 50 * $n
        if ([int]$measurement.success -ne $expected -or [int]$measurement.error -ne 0 -or [int]$measurement.attempted -ne $expected) {
            throw "Unexpected T7 counts for N=${n}: S=$($measurement.success), E=$($measurement.error), attempted=$($measurement.attempted)"
        }

        StopLabProcesses $server $aggregator
        $server = $null
        $aggregator = $null
        $journal = Import-Csv -LiteralPath (Join-Path $run 'server_journal.csv')
        if (-not ($journal | Where-Object { $_.operation -eq 'SHUTDOWN' -and $_.result -eq 'OK' })) {
            throw "Server journal lacks successful Aggregator SHUTDOWN for N=$n"
        }
        $metricsRows = Import-Csv -LiteralPath (Join-Path $run 'inference_metrics.csv')
        if ([int]$metricsRows[0].total -ne 0 -or [int]$metricsRows[1].total -ne 0) {
            throw "T7 PROBE unexpectedly changed inference aggregates for N=$n"
        }

        $row = [pscustomobject]@{
            N = $n
            S = [int]$measurement.success
            E = [int]$measurement.error
            T_s = [double]$measurement.time_s
            mean_RTT_ms = [double]$measurement.mean_rtt_ms
            S_per_s = [double]$measurement.throughput_sps
            delta_CPU_ms = [int]$measurement.cpu_delta_ms
            RAM_kb = [int]$measurement.ram_kb
            server_PID = [int]$measurement.server_pid
            port = $port
        }
        $script:results.Add($row)
        $row | Format-List | Out-String | Add-Content -LiteralPath (Join-Path $outRoot 'table19.txt')
        Write-Output "T7 N=$n S=$($row.S) E=$($row.E) T=$($row.T_s)s RTT=$($row.mean_RTT_ms)ms S/T=$($row.S_per_s)/s CPU=$($row.delta_CPU_ms)ms RAM=$($row.RAM_kb)KiB PID=$($row.server_PID)"
    } finally {
        if ($server -or $aggregator) { StopLabProcesses $server $aggregator }
    }
}

$script:results | Export-Csv -LiteralPath (Join-Path $outRoot 'table19.csv') -NoTypeInformation -Encoding utf8

