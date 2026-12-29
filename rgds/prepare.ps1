param([switch]$Chinese)
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
function GitCommand {
  git @args
  if ($LASTEXITCODE) { throw "Git command failed" }
}
New-Item -ItemType Directory -Force deps | Out-Null
GitCommand -C .. submodule update --init --depth 1 --jobs 6
if (!(Test-Path deps/vk)) {
  GitCommand clone https://github.com/KhronosGroup/Vulkan-Headers.git deps/vk
  GitCommand -C deps/vk checkout --detach b32b336a4e540ca06c830c48deee337b6f5bca20
}
if (!(Test-Path deps/glslang/bin/glslang.exe)) {
  curl.exe -fSL -o deps/glslang.zip https://github.com/KhronosGroup/glslang/releases/download/main-tot/glslang-main-windows-x86_64-release.zip
  if ($LASTEXITCODE) { throw 'glslang download failed' }
  if ((Get-FileHash deps/glslang.zip).Hash -ne 'D410C102EEA1FF8A17DCFC6457BBC7EF49A4BCE2405F53052E91B7D3C7AC4B02') {
    throw 'glslang archive changed. Check the release digest before updating the pinned version.'
  }
  Expand-Archive deps/glslang.zip deps/glslang
}
if (!(Test-Path deps/alsa/libasound.so.2.0.0)) {
  New-Item -ItemType Directory -Force deps/alsa/include | Out-Null
  Copy-Item -Recurse ../../xj-rgds/deps/usr/include/alsa deps/alsa/include
  Copy-Item ../../xj-rgds/deps/usr/lib/aarch64-linux-gnu/libasound.so.2.0.0 deps/alsa
}
if ($Chinese) {
  $archive = "deps/g2-2024.zip"
  if (!(Test-Path $archive)) {
    $url = "https://github.com/auronen/Gothic-2-localization/releases/download/4.7.2024.1/Gothic_2_NotR_Localized.zip"
    curl.exe -fsSL --retry 2 -o "$archive.new" $url
    if ($LASTEXITCODE) { throw 'Chinese localization download failed' }
    Move-Item "$archive.new" $archive
  }
  if ((Get-FileHash $archive).Hash -ne '465EDED180B052AF2E21EF51F953FCF4CA98EFECBD7DF2A05B99B7CEEB9496DB') {
    throw 'Unexpected localization archive. Expected 4.7.2024.1.'
  }
}
$repo = '../lib/Tempest'
$file = "$PSScriptRoot/port/tempest.patch"
git -C $repo apply --reverse --check $file 2>$null
if ($LASTEXITCODE) { GitCommand -C $repo apply $file }
