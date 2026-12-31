param([switch]$Chinese, [switch]$QA45, [string]$Game = "D:/SteamLibrary/steamapps/common/Gothic II", [string]$Python = "python", [int]$Jobs = 7, [string]$Sdk = "$PSScriptRoot/../../rgds-sdk", [string]$ShaderTool = "$PSScriptRoot/deps/glslang/bin/glslang.exe")
$ErrorActionPreference = 'Stop'
$env:RGDS_SDK = (Resolve-Path $Sdk).Path
$env:VULKAN_SDK = "$env:RGDS_SDK/sysroot"
$env:PATH = "$env:RGDS_SDK/tools/bin;$env:PATH"
$cmake = "$env:RGDS_SDK/tools/cmake/data/bin/cmake.exe"
$build = if ($QA45) { "$PSScriptRoot/build/qa45/cmake" } else { "$PSScriptRoot/build/native45" }
& $cmake -G Ninja -S "$PSScriptRoot/.." -B $build --toolchain "$PSScriptRoot/port/rgds.cmake" "-DGLSLANGVALIDATOR=$ShaderTool" -DCMAKE_BUILD_TYPE=Release -DHAVE_LIBATOMIC=OFF "-DRGDS_QA:BOOL=$($QA45.IsPresent)"
if ($LASTEXITCODE) { throw 'Configure failed' }
& $cmake --build $build --target Gothic2Notr -j $Jobs
if ($LASTEXITCODE) { throw 'Build failed' }
if ($QA45) {
  & "$env:RGDS_SDK/ziglang/zig.exe" objcopy --strip-all "$build/opengothic/Gothic2Notr-qa" "$PSScriptRoot/build/qa45/Gothic2Notr-qa"
  if ($LASTEXITCODE) { throw 'Strip failed' }
  return
}
New-Item -ItemType Directory -Force "$PSScriptRoot/stage/gothic2" | Out-Null
& "$env:RGDS_SDK/ziglang/zig.exe" objcopy --strip-all "$build/opengothic/Gothic2Notr" "$PSScriptRoot/stage/gothic2/Gothic2Notr"
if ($LASTEXITCODE) { throw 'Strip failed' }
if ($Chinese) {
  & $Python "$PSScriptRoot/port/localize.py" $Game "$PSScriptRoot/deps/g2-2024.zip" "$PSScriptRoot/stage/gothic2/zh"
  if ($LASTEXITCODE) { throw 'Localization preparation failed' }
}
$licenses = "$PSScriptRoot/stage/gothic2/licenses"
New-Item -ItemType Directory -Force $licenses | Out-Null
$upstream = "$PSScriptRoot/.."
$sources = @{
  OpenGothic = 'LICENSE'
  Tempest = 'lib/Tempest/LICENSE'
  ZenKit = 'lib/ZenKit/license.md'
  dmusic = 'lib/dmusic/LICENSE.md'
  Bullet = 'lib/bullet3/LICENSE.txt'
  TinySoundFont = 'lib/TinySoundFont/LICENSE'
  RapidJSON = 'lib/rapidjson/license.txt'
  OpenAL = 'lib/Tempest/Engine/thirdparty/openal-soft/COPYING'
  "OpenAL-BSD-3Clause" = 'lib/Tempest/Engine/thirdparty/openal-soft/BSD-3Clause'
  "OpenAL-LICENSE-pffft" = 'lib/Tempest/Engine/thirdparty/openal-soft/LICENSE-pffft'
  "SPIRV-Cross" = 'lib/Tempest/Engine/thirdparty/spirv_cross/LICENSE'
  libpng = 'lib/Tempest/Engine/thirdparty/libpng/libpng/LICENSE'
}
foreach ($name in $sources.Keys) {
  Copy-Item "$upstream/$($sources[$name])" "$licenses/$name.txt"
}
Copy-Item "$PSScriptRoot/port/Gothic2.sh" "$PSScriptRoot/stage/Gothic2.sh"
Copy-Item "$PSScriptRoot/port/alsoft.conf" "$PSScriptRoot/stage/gothic2/alsoft.conf"
