param(
  [switch]$Chinese,
  [string]$Device,
  [string]$Key = "$env:USERPROFILE/.ssh/rgds",
  [string]$Sdk = "$PSScriptRoot/../../rgds-sdk",
  [string]$Python = 'python'
)
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

function RunTool([string]$Tool) {
  & $Tool @args
  if ($LASTEXITCODE) { throw "$Tool failed ($LASTEXITCODE)" }
}

function Download([string]$Url, [string]$Hash, [string]$Name = (Split-Path -Leaf $Url)) {
  $path = "$PSScriptRoot/deps/$Name"
  if (!(Test-Path $path)) {
    RunTool curl.exe -fsSL --retry 3 -o "$path.part" $Url
    Move-Item "$path.part" $path
  }
  if ((Get-FileHash $path).Hash -ne $Hash) {
    throw "SHA256 mismatch for $path. Remove the invalid download and retry."
  }
  return $path
}

function ExtractDeb([string]$Package, [string]$Hash, [string]$Dest, [string]$Member) {
  $archive = Download "https://deb.debian.org/debian/pool/main/${Package}_arm64.deb" $Hash
  RunTool tar.exe -xf $archive -C deps data.tar.xz
  $extract = @'
import sys, tarfile
with tarfile.open('deps/data.tar.xz') as archive:
    prefix = './usr/' + sys.argv[2]
    for member in archive:
        if member.isfile() and (member.name == prefix or member.name.startswith(prefix + '/')):
            member.name = member.name.removeprefix('./usr/')
            archive.extract(member, sys.argv[1], filter='data')
'@
  RunTool $Python -c $extract $Dest $Member
}

New-Item -ItemType Directory -Force deps | Out-Null
RunTool git -C .. submodule update --init --depth 1 --jobs 6
$vk = 'b32b336a4e540ca06c830c48deee337b6f5bca20'
if (!(Test-Path deps/vk)) {
  RunTool git clone https://github.com/KhronosGroup/Vulkan-Headers.git deps/vk
  RunTool git -C deps/vk checkout --detach $vk
}
if ((git -C deps/vk rev-parse HEAD) -ne $vk) {
  throw "Expected Vulkan-Headers $vk in deps/vk"
}
if (!(Test-Path deps/glslang/bin/glslang.exe)) {
  $archive = Download 'https://github.com/KhronosGroup/glslang/releases/download/16.7.0/glslang-16.7.0-windows-x86_64-release.zip' '33AC52645145FE2F31F4D7BD451D9B5B8843A38D43EFB8945AAB49CC9FE28AE1'
  Expand-Archive $archive deps/glslang -Force
}

New-Item -ItemType Directory -Force deps/alsa | Out-Null
if (!(Test-Path deps/alsa/include/alsa/asoundlib.h)) {
  ExtractDeb 'a/alsa-lib/libasound2-dev_1.2.8-1+b1' '263668E5CE831D3A8426BD342BEBA7E94925E893A4A5A285252B8F3ED6B3F5EE' 'deps/alsa' 'include/alsa'
}
if (!(Test-Path deps/alsa/libasound.so.2.0.0)) {
  ExtractDeb 'a/alsa-lib/libasound2_1.2.8-1+b1' '9FA889400FCEE4B92C8F4A2FAFBB7F2CD33444D9EC1665A71002AB67C06114BB' 'deps/alsa' 'lib/aarch64-linux-gnu/libasound.so.2.0.0'
  Move-Item deps/alsa/lib/aarch64-linux-gnu/libasound.so.2.0.0 deps/alsa/
}

if ($Chinese) {
  Download 'https://github.com/auronen/Gothic-2-localization/releases/download/4.7.2024.1/Gothic_2_NotR_Localized.zip' '465EDED180B052AF2E21EF51F953FCF4CA98EFECBD7DF2A05B99B7CEEB9496DB' 'g2-2024.zip' | Out-Null
  if (!(Test-Path deps/py/PIL)) {
    RunTool $Python -m pip install --target deps/py Pillow==11.3.0
  }
}

if ($Device) {
  New-Item -ItemType Directory -Force "$Sdk/sysroot/include","$Sdk/sysroot/lib" | Out-Null
  if (!(Test-Path "$Sdk/ziglang/zig.exe")) {
    $zip = Download 'https://ziglang.org/download/0.13.0/zig-windows-x86_64-0.13.0.zip' 'D859994725EF9402381E557C60BB57497215682E355204D754EE3DF75EE3C158'
    RunTool tar.exe -xf $zip -C $Sdk
    Move-Item "$Sdk/zig-windows-x86_64-0.13.0" "$Sdk/ziglang"
  }
  if (!(Test-Path "$Sdk/tools/cmake/data/bin/cmake.exe") -or !(Test-Path "$Sdk/tools/bin/ninja.exe")) {
    RunTool $Python -m pip install --target "$Sdk/tools" cmake==3.31.6 ninja==1.11.1.4
  }
  if (!(Test-Path "$Sdk/sysroot/include/SDL2/SDL.h")) {
    $sdl = Download 'https://github.com/libsdl-org/SDL/releases/download/release-2.32.10/SDL2-2.32.10.tar.gz' '5F5993C530F084535C65A6879E9B26AD441169B3E25D789D83287040A9CA5165'
    RunTool tar.exe -xf $sdl -C deps SDL2-2.32.10/include
    Copy-Item -Recurse deps/SDL2-2.32.10/include "$Sdk/sysroot/include/SDL2"
  }
  if (!(Test-Path "$Sdk/sysroot/include/xf86drm.h")) {
    ExtractDeb 'libd/libdrm/libdrm-dev_2.4.114-1+b1' '26D7D0DCBBDA8ED023B57989E0FCA7F0FF8372DAAF654DAF8B3A362557BE5E21' "$Sdk/sysroot" 'include'
  }
  $libs = @{
    'libSDL2.so' = '/usr/lib/libSDL2-2.0.so.0'
    'libdrm.so' = '/usr/lib/libdrm.so.2'
    'libvulkan.so' = '/data/store/apps/peel3ds/runtime/vulkan/g29p1-7.2.7-banana/lib/libvulkan.so.1'
  }
  foreach ($name in $libs.Keys) {
    $dest = "$Sdk/sysroot/lib/$name"
    if (!(Test-Path $dest)) {
      RunTool scp -i $Key -o BatchMode=yes "${Device}:$($libs[$name])" "$dest.part"
      Move-Item "$dest.part" $dest
    }
  }
}

function Install-PortPatch([string]$Repo, [string]$File, [string]$Previous) {
  git -C $Repo apply --reverse --check $File 2>$null
  if (!$LASTEXITCODE) { return }
  git -C $Repo apply --check $File 2>$null
  if (!$LASTEXITCODE) {
    RunTool git -C $Repo apply $File
    return
  }

  if (!$Previous) {
    throw "Unexpected local changes in $Repo. Preserve them and apply $File to a clean checkout."
  }

  # Upgrade an exact da6b421 checkout only. Generate the transition against
  # a temporary index so failure cannot unpatch or stage the user's tree.
  $dir = New-Item -ItemType Directory (Join-Path ([IO.Path]::GetTempPath()) ([guid]::NewGuid().ToString()))
  $savedIndex = $env:GIT_INDEX_FILE
  $delta = Join-Path $dir.FullName "upgrade.patch"
  $index = Join-Path $dir.FullName "index"
  try {
    git -C $Repo diff --cached --quiet --ignore-submodules
    if ($LASTEXITCODE) { throw "Unexpected staged changes in $Repo" }
    RunTool git -C $Repo diff --ignore-submodules --abbrev=7 "--output=$delta"
    if ((Get-FileHash $delta).Hash -ne $Previous) {
      throw "Unexpected local changes in $Repo. Preserve them and apply $File to a clean checkout."
    }
    $env:GIT_INDEX_FILE = $index
    RunTool git -C $Repo read-tree HEAD
    RunTool git -C $Repo apply --cached $File
    RunTool git -C $Repo diff -R --ignore-submodules "--output=$delta"
    $env:GIT_INDEX_FILE = $savedIndex
    RunTool git -C $Repo apply --check $delta
    RunTool git -C $Repo apply $delta
  } finally {
    $env:GIT_INDEX_FILE = $savedIndex
    foreach ($path in $delta, $index, "$index.lock", $dir.FullName) {
      if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Force }
    }
  }
}

Install-PortPatch '../lib/Tempest' "$PSScriptRoot/port/tempest.patch" 'E8E829E2F287B2FF3C89B5770B917F37DF2F27E97864ED90D0E04C346DCDD12A'
Install-PortPatch '../lib/dmusic' "$PSScriptRoot/port/dmusic.patch" ''
