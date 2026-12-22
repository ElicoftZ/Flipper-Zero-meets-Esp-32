param(
    [int]$RunSeconds = 90,
    [string]$BuildDir = 'build_qemu',
    [string]$OutputDir = 'docs/qemu_live',
    [int]$Port = 5557,
    [int]$PollMs = 300,
    [string]$QemuPath = 'D:\Espressif\tools\qemu-xtensa\esp_develop_9.0.0_20240606\qemu\bin\qemu-system-xtensa.exe',
    [string]$PythonExe = 'D:\Espressif\python_env\idf5.4_py3.11_env\Scripts\python.exe',
    [string]$EfusePath = 'qemu_probe\efuse_calib.bin',
    [switch]$NoMerge
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

$repoRoot = Split-Path -Parent $PSScriptRoot
$buildAbs = Join-Path $repoRoot $BuildDir
$outAbs = Join-Path $repoRoot $OutputDir
$flashBin = Join-Path $buildAbs 'qemu_flash.bin'
$efuseBin = Join-Path $buildAbs 'qemu_efuse.bin'
$serialLog = Join-Path $buildAbs 'qemu_live_serial.log'
$qOut = Join-Path $buildAbs 'qemu_live_stdout.log'
$qErr = Join-Path $buildAbs 'qemu_live_stderr.log'

if (-not (Test-Path -LiteralPath $outAbs)) { New-Item -ItemType Directory -Path $outAbs | Out-Null }
Get-ChildItem -LiteralPath $outAbs -Filter 'frame_*.png' -File -ErrorAction SilentlyContinue | Remove-Item -Force

if (-not $NoMerge) {
    Write-Host '[live] merging qemu_flash.bin'
    Push-Location $buildAbs
    try {
        & $PythonExe -m esptool --chip=esp32s3 merge_bin --output=qemu_flash.bin --fill-flash-size=8MB '@flash_args' | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "esptool merge failed: $LASTEXITCODE" }
    } finally {
        Pop-Location
    }
}

$efuseSrc = Join-Path $repoRoot $EfusePath
if ((Test-Path -LiteralPath $efuseSrc) -and -not (Test-Path -LiteralPath $efuseBin)) {
    Copy-Item -LiteralPath $efuseSrc -Destination $efuseBin
} elseif ((Test-Path -LiteralPath $efuseSrc) -and (Test-Path -LiteralPath $efuseBin)) {
    $h1 = (Get-FileHash -LiteralPath $efuseSrc -Algorithm SHA256).Hash
    $h2 = (Get-FileHash -LiteralPath $efuseBin -Algorithm SHA256).Hash
    if ($h1 -ne $h2) {
        Write-Host '[live] installing calibrated efuse image'
        Copy-Item -LiteralPath $efuseSrc -Destination $efuseBin -Force
    }
}

foreach ($f in @($serialLog, $qOut, $qErr)) {
    if (Test-Path -LiteralPath $f) { Remove-Item -LiteralPath $f -Force }
}

$qemuArgs = @(
    '-M', 'esp32s3',
    '-drive', "file=$flashBin,if=mtd,format=raw",
    '-drive', "file=$efuseBin,if=none,format=raw,id=efuse",
    '-global', 'driver=nvram.esp32c3.efuse,property=drive,value=efuse',
    '-global', 'driver=timer.esp32s3.timg,property=wdt_disable,value=true',
    '-display', 'none',
    '-serial', "file:$serialLog",
    '-monitor', "tcp:127.0.0.1:$Port,server,nowait"
)

Write-Host ("[live] starting qemu, serial -> " + $serialLog)
$proc = Start-Process -FilePath $QemuPath -ArgumentList $qemuArgs -PassThru -WindowStyle Hidden -RedirectStandardOutput $qOut -RedirectStandardError $qErr
$sw = [System.Diagnostics.Stopwatch]::StartNew()

$fbAddr = $null
$width = 0
$height = 0
while ($sw.Elapsed.TotalSeconds -lt 30) {
    Start-Sleep -Milliseconds 200
    if (Test-Path -LiteralPath $serialLog) {
        $text = Get-Content -LiteralPath $serialLog -Raw -ErrorAction SilentlyContinue
        if ($text -match 'RAM frame fb=0x([0-9a-fA-F]+)\s+(\d+)x(\d+)') {
            $fbAddr = [Convert]::ToUInt64($Matches[1], 16)
            $width = [int]$Matches[2]
            $height = [int]$Matches[3]
            break
        }
    }
    $proc.Refresh()
    if ($proc.HasExited) { break }
}
if ($null -eq $fbAddr) {
    Write-Host '[live] never saw RAM frame address in serial log'
    if (Test-Path -LiteralPath $serialLog) { Get-Content -LiteralPath $serialLog -Tail 25 | ForEach-Object { Write-Host $_ } }
    if (-not $proc.HasExited) { Stop-Process -Id $proc.Id -Force }
    exit 2
}
Write-Host ("[live] fb=0x{0:X8} {1}x{2} -> {3}" -f $fbAddr, $width, $height, $outAbs)

$client = $null
$stream = $null
for ($try = 0; $try -lt 30 -and $null -eq $client; $try++) {
    try {
        $client = New-Object System.Net.Sockets.TcpClient
        $client.Connect('127.0.0.1', $Port)
        $stream = $client.GetStream()
        $stream.ReadTimeout = 3000
    } catch {
        if ($client) { $client.Close() }
        $client = $null
        Start-Sleep -Milliseconds 200
    }
}
if ($null -eq $client) {
    Write-Host '[live] could not connect to qemu monitor'
    if (-not $proc.HasExited) { Stop-Process -Id $proc.Id -Force }
    exit 2
}

function Read-UntilPrompt {
    param($Stream)
    $sb = New-Object System.Text.StringBuilder
    $tail = ''
    while ($true) {
        try { $b = $Stream.ReadByte() } catch { return $sb.ToString() }
        if ($b -lt 0) { return $sb.ToString() }
        [void]$sb.Append([char]$b)
        if ($sb.Length -ge 6) {
            $s = $sb.ToString()
            if ($s.EndsWith('(qemu) ')) { return $s }
        }
    }
}

function Send-Monitor {
    param($Stream, [string]$Command)
    $bytes = [System.Text.Encoding]::ASCII.GetBytes($Command + "`n")
    $Stream.Write($bytes, 0, $bytes.Length)
    $Stream.Flush()
    $null = Read-UntilPrompt $Stream
}

$null = Read-UntilPrompt $stream
$dumpPath = Join-Path $env:TEMP 'qemu_live_fb.bin'
$dumpForQemu = $dumpPath.Replace('\', '/')
$sha = [System.Security.Cryptography.SHA256]::Create()
$lastHash = ''
$frames = 0
$fbBytes = $width * $height * 2

function Save-Frame {
    param([byte[]]$Fb, [int]$W, [int]$H, [string]$Path)
    $bmp = New-Object System.Drawing.Bitmap($W, $H, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
    try {
        $rect = New-Object System.Drawing.Rectangle(0, 0, $W, $H)
        $data = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::WriteOnly, $bmp.PixelFormat)
        try {
            $stride = $data.Stride
            $buf = New-Object byte[] ($stride * $H)
            $o = 0
            for ($y = 0; $y -lt $H; $y++) {
                $row = $y * $W
                $bo = $y * $stride
                for ($x = 0; $x -lt $W; $x++) {
                    $v = [BitConverter]::ToUInt16($Fb, ($row + $x) * 2)
                    $r5 = ($v -shr 11) -band 0x1F
                    $g6 = ($v -shr 5) -band 0x3F
                    $b5 = $v -band 0x1F
                    $r = ($r5 -shl 3) -bor ($r5 -shr 2)
                    $g = ($g6 -shl 2) -bor ($g6 -shr 4)
                    $b = ($b5 -shl 3) -bor ($b5 -shr 5)
                    $i = $bo + $x * 3
                    $buf[$i] = [byte]$b
                    $buf[$i + 1] = [byte]$g
                    $buf[$i + 2] = [byte]$r
                }
            }
            [System.Runtime.InteropServices.Marshal]::Copy($buf, 0, $data.Scan0, $buf.Length)
        } finally {
            $bmp.UnlockBits($data)
        }
        $bmp.Save($Path, [System.Drawing.Imaging.ImageFormat]::Png)
    } finally {
        $bmp.Dispose()
    }
}

while ($sw.Elapsed.TotalSeconds -lt $RunSeconds) {
    $proc.Refresh()
    if ($proc.HasExited) { break }
    Send-Monitor $stream ("pmemsave 0x{0:X} {1} `"{2}`"" -f $fbAddr, $fbBytes, $dumpForQemu)
    if (Test-Path -LiteralPath $dumpPath) {
        $fb = [System.IO.File]::ReadAllBytes($dumpPath)
        if ($fb.Length -eq $fbBytes) {
            $hash = [Convert]::ToBase64String($sha.ComputeHash($fb))
            if ($hash -ne $lastHash) {
                $lastHash = $hash
                $frames++
                $png = Join-Path $outAbs ('frame_{0:D4}.png' -f $frames)
                Save-Frame -Fb $fb -W $width -H $height -Path $png
                Write-Host ("[live] {0:N1}s frame {1} -> {2}" -f $sw.Elapsed.TotalSeconds, $frames, $png)
            }
        }
    }
    Start-Sleep -Milliseconds $PollMs
}

try { $client.Close() } catch {}
$proc.Refresh()
if (-not $proc.HasExited) { Stop-Process -Id $proc.Id -Force }
Write-Host ("[live] done, {0} frames in {1}" -f $frames, $outAbs)
Write-Host ("[live] serial: " + $serialLog)
