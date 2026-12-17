[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidatePattern('^COM[1-9][0-9]*$')]
    [string]$Port,

    [string]$OutputPath = 'adc-capture.csv'
)

$ErrorActionPreference = 'Stop'

function Read-AdcCapture {
    param($Serial)

    $header = 'sample,elapsed_ms,raw_code,voltage_uV'
    $expectedSamples = 600
    $rows = [System.Collections.Generic.List[string]]::new()
    $timer = [System.Diagnostics.Stopwatch]::StartNew()
    $begun = $false
    $lastTime = -1

    while ($timer.Elapsed.TotalSeconds -lt 75) {
        if (-not $begun -and $timer.Elapsed.TotalSeconds -ge 10) {
            throw 'Geen ADC_CSV_BEGIN ontvangen. Controleer de COM-poort en de firmwareversie.'
        }

        try {
            $line = $Serial.ReadLine().TrimEnd([char]13)
        }
        catch {
            if ($_.Exception.GetBaseException() -is [System.TimeoutException]) {
                continue
            }
            throw
        }

        if ($line -match '^ADC_CSV_ERROR(?:,|$)') {
            throw "De STM32 heeft de meting afgebroken ($line)."
        }

        if (-not $begun) {
            $begun = $line -ceq 'ADC_CSV_BEGIN'
            continue
        }

        if ($line -ceq 'ADC_CSV_END') {
            $count = $rows.Count - 1
            if ($count -ne $expectedSamples) {
                throw "Onvolledige meting. Ontvangen $count van $expectedSamples meetregels."
            }
            return $rows.ToArray()
        }

        if ($rows.Count -eq 0) {
            if ($line -cne $header) {
                throw "Onverwachte CSV-kop ($line)."
            }
        }
        else {
            if ($rows.Count -gt $expectedSamples -or
                $line -cnotmatch '^([0-9]{1,9}),([0-9]{1,9}),(-?[0-9]{1,9}),(-?[0-9]{1,9})$') {
                throw "Ongeldige CSV-meetregel ($line)."
            }

            $sample = [int]$Matches[1]
            $time = [int]$Matches[2]
            $raw = [int]$Matches[3]
            if ($sample -ne $rows.Count -or $time -le $lastTime -or
                $raw -lt -32768 -or $raw -gt 32767) {
                throw "Meetregel buiten het verwachte bereik of uit volgorde ($line)."
            }
            $lastTime = $time
        }

        $rows.Add($line)
    }

    throw 'Geen volledig meetbestand ontvangen binnen 75 seconden.'
}

$destination = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputPath)
if (Test-Path -LiteralPath $destination) {
    throw "Doel bestaat al ($destination). Kies een andere waarde voor -OutputPath."
}
if (-not [System.IO.Directory]::Exists([System.IO.Path]::GetDirectoryName($destination))) {
    throw "De doelmap bestaat niet ($destination)."
}

$serial = [System.IO.Ports.SerialPort]::new(
    $Port, 115200, [System.IO.Ports.Parity]::None, 8, [System.IO.Ports.StopBits]::One
)
$serial.DtrEnable = $true
$serial.ReadTimeout = 500
$serial.WriteTimeout = 2000
$serial.NewLine = "`n"

try {
    try {
        $serial.Open()
    }
    catch {
        throw "Kan $Port niet openen. Controleer de COM-poort en sluit PuTTY als die de poort gebruikt. $($_.Exception.Message)"
    }

    $serial.DiscardInBuffer()
    $serial.Write('A')
    $csv = Read-AdcCapture -Serial $serial
}
finally {
    $serial.Dispose()
}

$temporary = "$destination.$([Guid]::NewGuid().ToString('N')).partial"
try {
    [System.IO.File]::WriteAllLines($temporary, [string[]]$csv, [System.Text.UTF8Encoding]::new($false))
    [System.IO.File]::Move($temporary, $destination)
}
finally {
    if ([System.IO.File]::Exists($temporary)) {
        [System.IO.File]::Delete($temporary)
    }
}

Write-Output "600 metingen opgeslagen in $destination"
