param(
    [string]$LlamaRepo = 'ggml-org/llama.cpp',
    [string]$LlamaTag = 'v1.1.0',
    [string]$LlamaCommit = '171527522610996f5f0acf12334e185156ca8f44',
    [string]$LlamaTarballSha256 = '370603b8d973f4c02cd68ff2b815859c0f71878a57075cf2758015ceb7fc7990',
    [string]$CoreVersion = '1.1.0-localcore.23',
    [string[]]$Abis = @('arm64-v8a', 'x86_64'),
    [int]$Parallel = 4
)

# Native tools (git/ninja/cmake) write progress and warnings to stderr. Handle
# failures through explicit $LASTEXITCODE checks instead of letting PowerShell
# convert that stream into terminating errors.
$ErrorActionPreference = 'Continue'
$repoRoot = Split-Path -Parent $PSScriptRoot
$refSlug = if ($LlamaRepo -eq 'ggml-org/llama.cpp') { '' } else { '-' + $LlamaCommit.Substring(0, 7) }
$llamaDir = Join-Path $repoRoot ".runtime-build\llama.cpp$refSlug"
$tarball = Join-Path $repoRoot ".runtime-build\llama-$LlamaTag$refSlug.tar.gz"
$extractRoot = Join-Path $repoRoot '.runtime-build\llama-src'
$buildRoot = Join-Path $repoRoot '.runtime-build\core'
$distRoot = Join-Path $repoRoot '.runtime-build\dist'
$sdkRoot = 'E:\AI\audio\env\android-sdk'
$ndk = Join-Path $sdkRoot 'ndk\27.3.13750724'
$toolchain = Join-Path $ndk 'build\cmake\android.toolchain.cmake'
$cmakeBin = Join-Path $sdkRoot 'cmake\3.22.1\bin'
if (-not (Test-Path -LiteralPath $toolchain -PathType Leaf)) { throw "Android NDK toolchain not found: $toolchain" }
if (-not (Test-Path -LiteralPath (Join-Path $cmakeBin 'cmake.exe') -PathType Leaf)) { throw "CMake not found: $cmakeBin" }

$env:ANDROID_HOME = $sdkRoot
$env:ANDROID_SDK_ROOT = $sdkRoot
$env:GRADLE_USER_HOME = 'E:\AI\audio\env\android-gradle-user-home'
$env:Path = "$cmakeBin;$env:ANDROID_HOME\platform-tools;$env:ANDROID_HOME\cmdline-tools\latest\bin;$env:Path"

# Fixed official tag tarball. No partial clone, no promisor blob fetches.
# Re-extracting an unchanged tree invalidates every ninja object and makes
# incremental builds impossible, so reuse only a tree that is verified by both
# the source marker and a successful reverse patch check.
$sourceMarker = Join-Path $llamaDir '.localcore-source'
$expectedMarker = "$LlamaTag|$LlamaCommit|$LlamaTarballSha256"
$patchPath = Join-Path $repoRoot 'native\patches\llama-v1.1.0-localcore.patch'
$savedEap = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
$reuse = $false
if ((Test-Path -LiteralPath $sourceMarker -PathType Leaf) -and (Test-Path -LiteralPath (Join-Path $llamaDir '.git')) -and (Test-Path -LiteralPath $patchPath -PathType Leaf)) {
    if ((Get-Content -LiteralPath $sourceMarker -Raw).Trim() -eq $expectedMarker) {
        git -C $llamaDir apply --reverse --check $patchPath 2>$null
        $reuse = ($LASTEXITCODE -eq 0)
    }
}
$ErrorActionPreference = $savedEap

if (-not $reuse) {
    $url = if ($LlamaRepo -eq 'ggml-org/llama.cpp') {
        "https://codeload.github.com/$LlamaRepo/tar.gz/refs/tags/$LlamaTag"
    } else {
        "https://codeload.github.com/$LlamaRepo/tar.gz/$LlamaCommit"
    }
    $valid = $false
    if (Test-Path -LiteralPath $tarball -PathType Leaf) {
        $actual = (Get-FileHash -Algorithm SHA256 $tarball).Hash.ToLowerInvariant()
        $valid = $actual -eq $LlamaTarballSha256
        if (-not $valid) { Remove-Item -LiteralPath $tarball -Force }
    }
    if (-not $valid) {
        & curl.exe -L --retry 8 --retry-all-errors --retry-delay 1 -o $tarball $url
        if ($LASTEXITCODE -ne 0) { throw "llama.cpp tarball download failed: $url" }
        $actual = (Get-FileHash -Algorithm SHA256 $tarball).Hash.ToLowerInvariant()
        if ($actual -ne $LlamaTarballSha256) { throw "llama.cpp tarball SHA-256 mismatch: expected $LlamaTarballSha256, got $actual" }
    }

    if (Test-Path -LiteralPath $extractRoot) { Remove-Item -LiteralPath $extractRoot -Recurse -Force }
    New-Item -ItemType Directory -Force $extractRoot | Out-Null
    & tar -xzf $tarball -C $extractRoot
    if ($LASTEXITCODE -ne 0) { throw 'llama.cpp tarball extraction failed' }
    $extracted = Get-ChildItem -LiteralPath $extractRoot -Directory | Where-Object { Test-Path -LiteralPath (Join-Path $_.FullName 'CMakeLists.txt') } | Select-Object -First 1
    if ($null -eq $extracted) { throw 'llama.cpp source tree not found in tarball' }
    if (Test-Path -LiteralPath $llamaDir) { Remove-Item -LiteralPath $llamaDir -Recurse -Force }
    Move-Item -LiteralPath $extracted.FullName -Destination $llamaDir

    # Local git baseline makes patch application and idempotence checks reproducible.
    git -c core.autocrlf=false -C $llamaDir init -q
    git -c core.autocrlf=false -C $llamaDir add -A
    git -c core.autocrlf=false -c user.email=local@core -c user.name=localcore -C $llamaDir commit -q -m "upstream $LlamaTag $LlamaCommit"
    if ($LASTEXITCODE -ne 0) { throw 'llama.cpp local git baseline failed' }
    Set-Content -LiteralPath $sourceMarker -Value $expectedMarker -Encoding ascii
}
$commit = $LlamaCommit

# Keep core patches reproducible; never hand-edit the cached upstream.
$patchMetadata = @()
foreach ($patchName in @('llama-v1.1.0-localcore.patch')) {
    $patchPath = Join-Path $repoRoot "native\patches\$patchName"
    # A failed reverse check is the expected "not applied yet" path; PowerShell
    # must not turn that native stderr into a terminating error.
    $savedEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    git -C $llamaDir apply --reverse --check $patchPath 2>$null
    $alreadyApplied = $LASTEXITCODE -eq 0
    $ErrorActionPreference = $savedEap
    if (-not $alreadyApplied) {
        git -C $llamaDir apply --check $patchPath
        if ($LASTEXITCODE -ne 0) { throw "$patchName does not match the pinned source" }
        git -C $llamaDir apply $patchPath
        if ($LASTEXITCODE -ne 0) { throw "$patchName failed" }
    }
    $patchMetadata += [ordered]@{
        name = $patchName
        sha256 = (Get-FileHash -Algorithm SHA256 $patchPath).Hash.ToLowerInvariant()
    }
}

New-Item -ItemType Directory -Force $buildRoot, $distRoot | Out-Null
$packageRoot = Join-Path $distRoot "localcore-core-$CoreVersion"
$resolvedDistRoot = [System.IO.Path]::GetFullPath($distRoot).TrimEnd('\') + '\'
$resolvedPackageRoot = [System.IO.Path]::GetFullPath($packageRoot)
if (-not $resolvedPackageRoot.StartsWith($resolvedDistRoot, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "Package directory escaped dist root: $resolvedPackageRoot"
}
if (Test-Path $packageRoot) { Remove-Item -LiteralPath $resolvedPackageRoot -Recurse -Force }

$libraries = [ordered]@{}
foreach ($abi in $Abis) {
    $buildDir = Join-Path $buildRoot $abi
    $cacheFile = Join-Path $buildDir 'CMakeCache.txt'
    if (Test-Path -LiteralPath $cacheFile -PathType Leaf) {
        $lines = Get-Content -LiteralPath $cacheFile
        $cachedDir = (($lines | Where-Object { $_ -like 'CMAKE_CACHEFILE_DIR:*' } | Select-Object -First 1) -replace '^CMAKE_CACHEFILE_DIR:INTERNAL=', '').Replace('\', '/').TrimEnd('/')
        $cachedHome = (($lines | Where-Object { $_ -like 'CMAKE_HOME_DIRECTORY:*' } | Select-Object -First 1) -replace '^CMAKE_HOME_DIRECTORY:INTERNAL=', '').Replace('\', '/').TrimEnd('/')
        $expectedDir = ([System.IO.Path]::GetFullPath($buildDir)).Replace('\', '/').TrimEnd('/')
        $expectedHome = ([System.IO.Path]::GetFullPath((Join-Path $repoRoot 'native\core'))).Replace('\', '/').TrimEnd('/')
        if ($cachedDir -ine $expectedDir -or $cachedHome -ine $expectedHome) {
            Remove-Item -LiteralPath $buildDir -Recurse -Force
        }
    }
    cmake -S (Join-Path $repoRoot 'native\core') -B $buildDir -G Ninja `
        "-DCMAKE_TOOLCHAIN_FILE=$toolchain" `
        "-DANDROID_ABI=$abi" `
        '-DANDROID_PLATFORM=android-28' `
        '-DANDROID_STL=c++_static' `
        "-DLLAMA_CPP_DIR=$llamaDir" `
        "-DLOCALCORE_CORE_VERSION=$CoreVersion" `
        "-DLOCALCORE_LLAMA_VERSION=$LlamaTag-$commit" `
        '-DLOCALCORE_CORE_ABI_VERSION=1' `
        '-DCMAKE_BUILD_TYPE=Release'
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed for $abi" }
    cmake --build $buildDir --target localcore_core --parallel $Parallel
    if ($LASTEXITCODE -ne 0) { throw "Core build failed for $abi" }
    $library = Get-ChildItem -Path $buildDir -Filter 'liblocalcore_core.so*' -Recurse -File |
        Where-Object { $_.Name -eq 'liblocalcore_core.so' } | Select-Object -First 1
    if ($null -eq $library) { throw "liblocalcore_core.so not found for $abi" }
    $target = Join-Path $packageRoot "jniLibs\$abi"
    New-Item -ItemType Directory -Force $target | Out-Null
    Copy-Item -LiteralPath $library.FullName -Destination (Join-Path $target 'liblocalcore_core.so')
    $libraries[$abi] = [ordered]@{
        sha256 = (Get-FileHash -Algorithm SHA256 $library.FullName).Hash.ToLowerInvariant()
        size = $library.Length
    }
}

$metadata = [ordered]@{
    schemaVersion = 1
    coreAbi = 1
    coreVersion = $CoreVersion
    llamaTag = $LlamaTag
    llamaCommit = $commit
    llamaTarballSha256 = $LlamaTarballSha256
    localcoreCommit = (git -C $repoRoot rev-parse HEAD).Trim()
    coreSourceSha256 = (Get-FileHash -Algorithm SHA256 (Join-Path $repoRoot 'native\core\localcore_core.cpp')).Hash.ToLowerInvariant()
    abiHeaderSha256 = (Get-FileHash -Algorithm SHA256 (Join-Path $repoRoot 'native\include\localcore_core_api.h')).Hash.ToLowerInvariant()
    patches = $patchMetadata
    abis = $Abis
    libraries = $libraries
}
$metadata | ConvertTo-Json -Depth 5 | Set-Content -Encoding utf8 (Join-Path $packageRoot 'core.json')
$zip = Join-Path $distRoot "localcore-core-$CoreVersion-android.zip"
if (Test-Path $zip) { Remove-Item -LiteralPath $zip -Force }
Add-Type -AssemblyName System.IO.Compression.FileSystem
if (Test-Path -LiteralPath $zip) { Remove-Item -LiteralPath $zip -Force }
[System.IO.Compression.ZipFile]::CreateFromDirectory($resolvedPackageRoot, $zip, [System.IO.Compression.CompressionLevel]::Optimal, $false)
$hash = (Get-FileHash -Algorithm SHA256 $zip).Hash.ToLowerInvariant()
$size = (Get-Item $zip).Length
$assetUrl = "https://github.com/CCSSNE/LocalCore/releases/download/core-stable/$(Split-Path -Leaf $zip)"
$variants = [ordered]@{}
foreach ($abi in $Abis) {
    $variants[$abi] = [ordered]@{
        url = $assetUrl
        size = $size
        sha256 = $hash
        entry = "jniLibs/$abi/liblocalcore_core.so"
    }
}
$manifest = [ordered]@{
    schemaVersion = 1
    core = [ordered]@{
        id = 'localcore.core'
        type = 'core'
        version = $CoreVersion
        coreAbi = 1
        llamaTag = $LlamaTag
        llamaCommit = $commit
        variants = $variants
    }
}
$manifest | ConvertTo-Json -Depth 8 | Set-Content -Encoding utf8 (Join-Path $distRoot 'core-manifest.json')
Write-Output $zip
Write-Output (Join-Path $distRoot 'core-manifest.json')
Write-Output "sha256=$hash size=$size llama=$commit"
