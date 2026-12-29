param(
  [string]$Device = "root@192.168.10.61",
  [string]$Key = "$env:USERPROFILE/.ssh/rgds",
  [string]$Game = "D:/SteamLibrary/steamapps/common/Gothic II",
  [string]$Cover = "${env:ProgramFiles(x86)}/Steam/appcache/librarycache/39510/library_600x900.jpg",
  [switch]$CoverOnly,
  [switch]$InstallData,
  [switch]$VerifyData
)
$ErrorActionPreference = 'Stop'
$ports = '/data/roms/ports'
$target = "$ports/gothic2"
$dirs = 'Data','_work','system'
function Remote([string]$Command) {
  ssh -i $Key -o BatchMode=yes $Device $Command
  if ($LASTEXITCODE) { throw "Remote command failed" }
}
function CopyPortFile([string]$File, [string]$Dest) {
  scp -i $Key -o BatchMode=yes $File "${Device}:${Dest}.new"
  if ($LASTEXITCODE) { throw "Transfer failed for $File" }
  Remote "mv '$Dest.new' '$Dest'"
}
$requireCover = $CoverOnly -or $PSBoundParameters.ContainsKey('Cover')
function InstallCover {
  if (!(Test-Path -LiteralPath $Cover -PathType Leaf)) {
    if ($requireCover) { throw "Cover not found: $Cover" }
    return
  }
  Add-Type -AssemblyName System.Drawing
  $box = "$PSScriptRoot/stage/media/box"
  New-Item -ItemType Directory -Force $box | Out-Null
  $source = [System.Drawing.Image]::FromFile((Resolve-Path -LiteralPath $Cover).Path)
  try {
    $png = [System.Drawing.Bitmap]::new($source, 300, 450)
    try {
      $png.Save("$box/Gothic2.png", [System.Drawing.Imaging.ImageFormat]::Png)
    } finally { $png.Dispose() }
  } finally { $source.Dispose() }
  Copy-Item "$box/Gothic2.png" "$box/Gothic2.sh.png"
  Remote "mkdir -p '$ports/media/box'"
  foreach ($name in 'Gothic2.png','Gothic2.sh.png') {
    CopyPortFile "$box/$name" "$ports/media/box/$name"
  }
  Remote "touch -c '$ports/Gothic2.sh'"
}
if ($CoverOnly) {
  InstallCover
  return
}
Remote "mkdir -p '$target/game'"
if ($InstallData) {
  Remote 'test -z "$(ls -A /data/roms/ports/gothic2/game)"'
  $resolved = (Resolve-Path $Game).Path
  $env:GOTHIC_SOURCE = $resolved
  $env:GOTHIC_KEY = (Resolve-Path $Key).Path
  $env:GOTHIC_DEVICE = $Device
  cmd.exe /c 'tar -cf - -C "%GOTHIC_SOURCE%" Data _work system | ssh -i "%GOTHIC_KEY%" -o BatchMode=yes "%GOTHIC_DEVICE%" "tar -xf - -C /data/roms/ports/gothic2/game"'
  if ($LASTEXITCODE) { throw 'Game transfer failed' }
  $VerifyData = $true
}
if ($VerifyData) {
  $resolved = (Resolve-Path $Game).Path
  $hashes = foreach ($dir in $dirs) {
    Get-ChildItem -LiteralPath "$resolved/$dir" -File -Recurse | ForEach-Object {
      $name = [IO.Path]::GetRelativePath($resolved, $_.FullName).Replace('\','/')
      "$((Get-FileHash -LiteralPath $_.FullName).Hash.ToLowerInvariant())  $name"
    }
  }
  [IO.File]::WriteAllText("$PSScriptRoot/data.sha256", ($hashes -join "`n") + "`n")
  CopyPortFile "$PSScriptRoot/data.sha256" "$target/data.sha256"
  Remote 'cd /data/roms/ports/gothic2/game && sha256sum -c ../data.sha256 > ../verify.log && test "$(find . -type f | wc -l)" -eq "$(wc -l < ../data.sha256)"'
}
if (Test-Path "$PSScriptRoot/stage/gothic2/zh/theme.bin") {
  Remote "mkdir -p '$target/zh'"
  foreach ($name in 'GOTHIC.DAT','MENU.DAT','OU.BIN','font.bin','theme.bin','strings.bin') {
    CopyPortFile "$PSScriptRoot/stage/gothic2/zh/$name" "$target/zh/$name"
  }
}
CopyPortFile "$PSScriptRoot/stage/gothic2/Gothic2Notr" "$target/Gothic2Notr"
CopyPortFile "$PSScriptRoot/stage/gothic2/alsoft.conf" "$target/alsoft.conf"
CopyPortFile "$PSScriptRoot/stage/Gothic2.sh" "$ports/Gothic2.sh"
Remote "mkdir -p '$target/licenses'"
scp -i $Key -o BatchMode=yes "$PSScriptRoot/stage/gothic2/licenses/*.txt" "${Device}:$target/licenses/"
if ($LASTEXITCODE) { throw "License transfer failed" }
Remote "chmod +x '$ports/Gothic2.sh' '$target/Gothic2Notr'"
InstallCover
