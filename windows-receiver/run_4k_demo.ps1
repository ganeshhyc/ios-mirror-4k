param(
    [ValidateSet("h264", "hevc")]
    [string]$Codec = "h264",
    [int]$Width = 3840,
    [int]$Height = 2160,
    [int]$Fps = 60,
    [int]$BitrateMbps = 50,
    [int]$Port = 9000
)

$binDir = Join-Path $PSScriptRoot "build\Release"
$receiver = Join-Path $binDir "ios_mirror_receiver.exe"
$sender = Join-Path $binDir "test_sender.exe"

if (-not (Test-Path $receiver) -or -not (Test-Path $sender)) {
    Write-Host "Binaries not built yet. Running build.ps1 first..." -ForegroundColor Yellow
    & (Join-Path $PSScriptRoot "build.ps1") -Config Release
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

$proc = Start-Process -FilePath $receiver -ArgumentList "--listen $Port" -PassThru
Start-Sleep -Milliseconds 600
try {
    & $sender --host 127.0.0.1 --port $Port --codec $Codec --width $Width --height $Height --fps $Fps --bitrate-mbps $BitrateMbps --duration 0
} finally {
    if (-not $proc.HasExited) {
        Stop-Process -Id $proc.Id -ErrorAction SilentlyContinue
    }
}
