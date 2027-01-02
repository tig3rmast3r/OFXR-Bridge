param(
    [Parameter(Mandatory=$true)][string]$BuildDir,
    [Parameter(Mandatory=$true)][string]$OutDir,
    [int]$Version=1385,
    [string]$SourceDir,
    [string]$CrtSource,
    [string]$AirFrameSource,
    [switch]$StandaloneInstaller,
    [switch]$AllowMissingX86Layer
)
$ErrorActionPreference='Stop'
if(-not $SourceDir){$SourceDir=Split-Path -Parent $PSScriptRoot}
$SourceDir=[IO.Path]::GetFullPath($SourceDir)
$BuildDir=[IO.Path]::GetFullPath($BuildDir)
$OutDir=[IO.Path]::GetFullPath($OutDir)
$release=Join-Path $BuildDir 'Release'
if(-not (Test-Path -LiteralPath (Join-Path $release 'OFXRBridgeTray.exe'))){$release=$BuildDir}
function Hash([string]$Path){return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()}
function PeAuthenticodeHash([string]$Path){
    $data=[IO.File]::ReadAllBytes($Path)
    if($data.Length -lt 64 -or $data[0] -ne 77 -or $data[1] -ne 90){throw "Not a PE binary: $Path"}
    $pe=[BitConverter]::ToInt32($data,60)
    if($pe -lt 0 -or $pe+24+112+40 -gt $data.Length -or [BitConverter]::ToUInt32($data,$pe) -ne 0x4550 -or [BitConverter]::ToUInt16($data,$pe+24) -ne 0x20b){throw "Not a PE32+ binary: $Path"}
    $chkOff=$pe+24+64
    $secDirOff=$pe+24+112+32
    $secVa=[BitConverter]::ToUInt32($data,$secDirOff)
    $secSz=[BitConverter]::ToUInt32($data,$secDirOff+4)
    $end=$data.Length
    if($secSz -gt 0){
        if($secVa -lt $secDirOff+8 -or ([int64]$secVa+$secSz) -ne $data.Length){throw "Invalid PE security directory: $Path"}
        $end=$secVa
    }elseif($secVa -ne 0){throw "Invalid PE security directory: $Path"}
    $sha=[Security.Cryptography.SHA256]::Create()
    $ms=[IO.MemoryStream]::new()
    try{
        $ms.Write($data,0,$chkOff)
        $ms.Write($data,$chkOff+4,$secDirOff-($chkOff+4))
        $ms.Write($data,$secDirOff+8,$end-($secDirOff+8))
        return ([BitConverter]::ToString($sha.ComputeHash($ms.ToArray()))).Replace('-','').ToLowerInvariant()
    }finally{$ms.Dispose();$sha.Dispose()}
}
function Assert-RifeVulkanPayload([string]$Root){
    $rootPath=[IO.Path]::GetFullPath($Root).TrimEnd('\','/')
    $payload=Join-Path $rootPath 'rife-vulkan'
    $manifest=Join-Path $payload 'manifest.json'
    if(-not (Test-Path -LiteralPath $manifest)){throw 'The integrated Radeon installer requires a sealed rife-vulkan payload. Build it before packaging.'}
    $data=Get-Content -LiteralPath $manifest -Raw|ConvertFrom-Json
    if($data.schema -ne 1 -or $data.backend -ne 'vulkan' -or @($data.source.PSObject.Properties).Count -eq 0){throw 'Invalid Radeon payload/source manifest.'}
    foreach($required in @('native/rife_vulkan/worker.cpp','native/rife_vulkan/fused_warp.hpp','native/rife_vulkan/CMakeLists.txt','tools/prepare_rife_vulkan_deps.py','tools/vulkan_compile.py','tools/install_rife_vulkan.py','tools/rife_install_common.py','tools/rife_archive.py')){
        if($null -eq $data.source.PSObject.Properties[$required]){throw ('Missing Radeon source pin: '+$required)}
    }
    foreach($required in @('dependencies.json','ofxr_rife_vulkan.exe','pnnx.exe')){
        if($null -eq $data.files.PSObject.Properties[$required]){throw ('Missing Radeon payload pin: '+$required)}
    }
    foreach($item in $data.files.PSObject.Properties){
        $path=[IO.Path]::GetFullPath((Join-Path $payload $item.Name))
        if(-not $path.StartsWith($payload+[IO.Path]::DirectorySeparatorChar,[StringComparison]::OrdinalIgnoreCase) -or -not (Test-Path -LiteralPath $path) -or (Hash $path) -ne $item.Value){throw ('Radeon payload integrity mismatch: '+$item.Name)}
    }
    foreach($item in $data.source.PSObject.Properties){
        $path=[IO.Path]::GetFullPath((Join-Path $rootPath $item.Name))
        if(-not $path.StartsWith($rootPath+[IO.Path]::DirectorySeparatorChar,[StringComparison]::OrdinalIgnoreCase) -or -not (Test-Path -LiteralPath $path) -or (Hash $path) -ne $item.Value){throw ('Radeon source changed; rebuild/reseal its payload before packaging: '+$item.Name)}
    }
    if((Hash (Join-Path $rootPath 'native/rife_vulkan/dependencies.json')) -ne $data.files.'dependencies.json'){throw 'Radeon dependency pins changed; reseal the payload before packaging.'}
    return $data
}
function NormalizedHash([string]$Path){
    $text=[Text.Encoding]::UTF8.GetString([IO.File]::ReadAllBytes($Path)).Replace("`r`n","`n")
    $algorithm=[Security.Cryptography.SHA256]::Create()
    try{return ([BitConverter]::ToString($algorithm.ComputeHash([Text.Encoding]::UTF8.GetBytes($text)))).Replace('-','').ToLowerInvariant()}finally{$algorithm.Dispose()}
}
function Copy-Relative([string]$From,[string]$Relative,[string]$Stage){
    $to=Join-Path $Stage $Relative
    [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($to))|Out-Null
    Copy-Item -LiteralPath $From -Destination $to
    if((Hash $From) -ne (Hash $to)){throw "Copy verification failed: $Relative"}
}
function Require-X64([string]$Path){
    $bytes=[IO.File]::ReadAllBytes($Path)
    if($bytes.Length -lt 64 -or $bytes[0] -ne 77 -or $bytes[1] -ne 90){throw "Not a PE binary: $Path"}
    $offset=[BitConverter]::ToInt32($bytes,60)
    if($offset -lt 0 -or $offset+6 -gt $bytes.Length -or [BitConverter]::ToUInt32($bytes,$offset) -ne 0x4550 -or [BitConverter]::ToUInt16($bytes,$offset+4) -ne 0x8664){throw "Not a Windows x64 binary: $Path"}
}
$vulkanManifest=Assert-RifeVulkanPayload $SourceDir
$lockPath=Join-Path $SourceDir 'python/rife/runtime-lock.json'
$manifestPath=Join-Path $SourceDir 'python/rife/overlay-manifest.json'
$lock=Get-Content -LiteralPath $lockPath -Raw|ConvertFrom-Json
$overlay=Get-Content -LiteralPath $manifestPath -Raw|ConvertFrom-Json
if($overlay.schema -ne 1 -or $overlay.base_commit -ne $lock.model_source.commit){throw 'RIFE base/overlay revision mismatch.'}
foreach($asset in @($lock.assets)+@($lock.tensorrt_backend.assets)+@($lock.upstream_source)){
    if($asset.sha256 -notmatch '^[0-9a-f]{64}$' -or $asset.bytes -le 0 -or -not $asset.url.StartsWith('https://')){throw 'Every RIFE dependency needs a fixed HTTPS URL, byte size and SHA256.'}
}
$appRoot=[IO.Path]::GetFullPath((Join-Path $SourceDir 'python/rife'))
$overlayFiles=@($overlay.files.PSObject.Properties)
if($overlayFiles.Count -ne 17){throw 'Expected the complete reviewed 17-file RIFE overlay.'}
foreach($item in $overlayFiles){
    $path=[IO.Path]::GetFullPath((Join-Path $appRoot $item.Name))
    if(-not $path.StartsWith($appRoot+[IO.Path]::DirectorySeparatorChar,[StringComparison]::OrdinalIgnoreCase)){throw 'Overlay path escapes its source root.'}
    if((NormalizedHash $path) -ne $item.Value){throw "RIFE overlay source differs from its manifest: $($item.Name)"}
}
$actualOverlay=@(Get-ChildItem -LiteralPath $appRoot -Recurse -File|Where-Object{$_.FullName -notmatch '[\\/]__pycache__[\\/]' -and $_.Name -ne 'overlay-manifest.json'})
if($actualOverlay.Count -ne $overlayFiles.Count){throw 'Unlisted files exist in the RIFE overlay source.'}
if(-not $AirFrameSource){$AirFrameSource=Join-Path $SourceDir 'airframe'}
$airframe=[ordered]@{
    'airframexr_rife.dll'='c62beb8e4cfc02e6d337a49dcaf27910b1aadcb32fe57beaa0842bdd66bfe6f8'
    'rife44.afxw'='c844ab0f69a154abafa840bc7906c7084bb5299950a65aeb585b15742e78e18f'
    'fp8/airframexr_rife.dll'='301049753844b56edd29168ab683ef771618e8f320609133c4e848e7d1b2c0e8'
    'fp8/rife44.afxw'='b38fe9bcbc4620c77b8ae235d5c6877fad26fa6a5ff6de746780ac2ab38ec48f'
    'LICENSE'='2713280e2d4eb8dc0a34d9e784d19b645fab70885f7d5cbc112275c6f257b406'
    'SOURCE.txt'='018846790ec46a6ecb9233588bbd5a133b983d0d131990c9bdee93b62d942e3a'
    'third_party/licenses/CUTLASS-LICENSE.txt'='ad1513ca983da737a6843364ad19e8424a56d860736c2da773b8c5be527e1475'
    'third_party/licenses/Practical-RIFE-LICENSE.txt'='7932fb49341512b959b1744a6d9cbb39e5a1ec89da438a34d0454d5d8df9fecd'
    'third_party/licenses/vs-rife-LICENSE.txt'='aea942caf766b16e6ef0b26e033fa92c0dea3124f6f7ad4a18ca1fb43e010d40'
    'THIRD_PARTY_NOTICES.md'='9f73af48dc06914b44afed3f6b656b5c63eaaf2fa2542dcaaf0b9e9751b60077'
}
$airframeDllAuthHashes=@{
    'airframexr_rife.dll'='b3c323f923fa3a45c3dcbdfde8e4f54041e5562129e3b9cc7608b9374aea2840'
    'fp8/airframexr_rife.dll'='e0c22eed7484a058c518e006b85d15d1b4cc5cff7aa8c0641207447d8b135492'
}
foreach($entry in $airframe.GetEnumerator()){
    $assetPath=Join-Path $AirFrameSource $entry.Key
    if($airframeDllAuthHashes.ContainsKey($entry.Key)){
        if((PeAuthenticodeHash $assetPath) -ne $airframeDllAuthHashes[$entry.Key]){throw "AirFrameXR v2.0.6/2.0.7 PE digest mismatch: $($entry.Key)"}
    }elseif((Hash $assetPath) -ne $entry.Value){throw "AirFrameXR v2.0.6/2.0.7 asset mismatch: $($entry.Key)"}
}
$binaries=[ordered]@{
    'airframe/ofxr_rife_cuda.exe'='ofxr_rife_cuda.exe'
    'OFXRBridgeTray.exe'='OFXRBridgeTray.exe'
    'ofxr/XR_APILAYER_XRFrameBridge_diagnostic.dll'='XR_APILAYER_XRFrameBridge_diagnostic.dll'
    'ofxr/XR_APILAYER_OFXR_foveated.dll'='XR_APILAYER_OFXR_foveated.dll'
    'ofxr/OFXR_vulkan_queue_layer.dll'='OFXR_vulkan_queue_layer.dll'
    'ofxr/nvngx.dll_dlssg.dll'='nvngx.dll_dlssg.dll'
    'ofxr/nvngx.dll_dlssnr.dll'='nvngx.dll_dlssnr.dll'
}
$providers=[ordered]@{
    'PDAFWPlugin.dll'='5f3cfc38903ac438241a3c47cb4bc3ac329cb39b056e33a63c20045fe15336f9'
    'nvngx_dlssg.dll'='ff6e90eb78b827927dff5b4ecc6b1c870c2e9bca29ed9f48c7d348cc9e170b82'
    'ofxr_amd_fidelityfx_framegeneration_dx12.dll'='12a5081257ec95b0b53ad51b4a87fb3c03f97fe0bbb59f9496968f8d50ef93a6'
}
foreach($name in $binaries.Values){Require-X64 (Join-Path $release $name)}
# 0.2 V576: the 32-bit layer for 32-bit games (required unless -AllowMissingX86Layer).
$x86Layer=Join-Path $release 'ofxr_x86/XR_APILAYER_XRFrameBridge_diagnostic.dll'
if(Test-Path -LiteralPath $x86Layer){
    $bytes=[IO.File]::ReadAllBytes($x86Layer);$offset=[BitConverter]::ToInt32($bytes,60)
    if([BitConverter]::ToUInt16($bytes,$offset+4) -ne 0x14c){throw 'ofxr_x86 holds a layer that is not 32-bit.'}
    $binaries['ofxr_x86/XR_APILAYER_XRFrameBridge_diagnostic.dll']='ofxr_x86/XR_APILAYER_XRFrameBridge_diagnostic.dll'
}elseif(-not $AllowMissingX86Layer){
    throw 'Missing 32-bit layer (ofxr_x86/XR_APILAYER_XRFrameBridge_diagnostic.dll). Build with Build-Autonomous.ps1 (without -SkipX86Layer) before packaging.'
}
$versionInfo=[Diagnostics.FileVersionInfo]::GetVersionInfo((Join-Path $release 'OFXRBridgeTray.exe'))
if($versionInfo.FileMajorPart -ne 0 -or $versionInfo.FileMinorPart -ne 5 -or $versionInfo.FileBuildPart -ne 1 -or $versionInfo.FilePrivatePart -ne $Version){throw 'Tray binary version does not match the requested 0.5.1 build.'}
foreach($name in $providers.Keys){
    $path=Join-Path (Join-Path $release 'ofxr') $name
    Require-X64 $path
    if((Hash $path) -ne $providers[$name]){throw "Pinned provider differs: $name"}
}
if(-not $CrtSource){
    $candidate=Join-Path $PSScriptRoot 'rife-msvc-crt'
    if(Test-Path -LiteralPath $candidate){$CrtSource=$candidate}
    else{
        $vswhere=Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
        if(Test-Path -LiteralPath $vswhere){
            $installation=& $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
            if($installation){$CrtSource=Join-Path $installation ('VC/Redist/MSVC/'+$lock.msvc_crt.version+'/x64/Microsoft.VC143.CRT')}
        }
    }
}
if(-not $CrtSource){throw 'Provide -CrtSource with the pinned Microsoft.VC143.CRT folder. No latest redistributable is downloaded.'}
$CrtSource=[IO.Path]::GetFullPath($CrtSource)
foreach($item in $lock.msvc_crt.files){
    $path=Join-Path $CrtSource $item.name
    if((Get-Item -LiteralPath $path).Length -ne $item.bytes -or (Hash $path) -ne $item.sha256){throw "Pinned CRT file differs: $($item.name)"}
}
$crtLicense=Join-Path $SourceDir 'licenses/MSVC_CRT_LICENSE.rtf'
if((NormalizedHash $crtLicense) -ne '8facd2af82a812f1107b5ef0362b28ff0648ff8d8eb237e888a9b1a0ed21847c'){throw 'The pinned Microsoft redistributable license is missing or modified.'}
$documents=@('docs/NIGHTLY_RELEASE_v1026.md','docs/NIGHTLY_RELEASE_v1017.md','docs/NIGHTLY_RELEASE_v1002.md','docs/NIGHTLY_RELEASE_v1001.md','docs/NIGHTLY_RELEASE_v1000.md','docs/NIGHTLY_RELEASE_v998.md','OptiScaler.ini','docs/NIGHTLY_RELEASE_v994.md','docs/V994_RADEON_ROUTES.md','docs/V993_RESHADE_MENU.md','docs/R1006_RESHADE_DXGI_COMPAT.md','docs/R1005_OSR_GAP_STABILITY.md','docs/R1002_OSR_ADMISSION.md','docs/R1003_OSR_RELEASE_CAPTURE.md','docs/R1001_OPTISCALER_MOTION.md','docs/R1000_OPTISCALER.md','README.md','CHANGELOG.md','docs/TROUBLESHOOTING.md','docs/FOVEATED.md','docs/NEURAL_RENDERING.md','docs/GAMES_AND_MODS.md','docs/BUILDING.md','docs/STATUS_JSON.md','LICENSE','licenses/ATTRIBUTION.md','licenses/MSVC_CRT_LICENSE.rtf','docs/RIFE.md','docs/BUILDING_RIFE.md','docs/V849_NR_CAPTURE.md','docs/V850_MSFS_NR.md','docs/V851_NR_STARTUP.md','docs/V852_NR_COLOUR.md','docs/V862_RIFE_TIMEOUT.md','docs/V863_RIFE_PRECOMPILE.md','docs/V864_RIFE_OVERLAY_UPDATE.md','docs/V865_RIFE_PIPELINE.md','docs/V866_RIFE_OUTPUT_BANKS.md','docs/V867_RIFE_INPUT_TIMING.md','docs/V868_RIFE_FRACTION_BATCH.md','docs/V886_D11_FG_CAPTURE.md','docs/V890_OSR_VISIBLE_WARP.md','docs/V891_OSR_DISOCCLUSION_DEPTH.md','docs/OSR_HISTORY.md','docs/V892_BENCHMARK_MEMORY.md','docs/V893_UI_AND_INVENTORY.md','docs/V894_UEVR_PANEL_LIFETIME.md','docs/V895_UEVR_AUXILIARY_BUDGET.md','docs/V896_SHARED_UI_ATLAS.md','docs/V897_AUTOMATIC_UI_BUDGET.md','docs/V898_BENCHMARK_RECONFIGURE.md','docs/V899_RIFE_READINESS_RECOVERY.md','docs/V900_CPU_METER.md','docs/V901_PROJECTION_CONTINUITY.md','docs/V902_OSR_PREVIOUS_BASE.md','docs/V903_OSR_V889_ONLY.md','docs/V904_OSR_CURRENT_MOTION.md','docs/V905_OSR_INTERLEAVED_GATE.md','docs/V906_OSR_CURRENT_SCREEN_MOTION.md','docs/V907_OSR_TRUSTED_EDGE_MOTION.md','docs/V908_LUKE_RIFE_ASYNC.md','docs/V909_GTA_LUKE_LAYOUT.md','docs/V910_OSR_NATIVE_ADJACENT.md','docs/V911_OSR_ADJACENT_HEAD_MOTION.md','docs/V912_GTA_OSR.md','docs/V913_GTA_ORIGIN_RGB_COST.md','docs/V914_BASIC_DEFAULTS.md','docs/V915_HFW_LUKE_LAYOUT.md','docs/V916_RIFE_PRECOMPILE_PROGRESS.md','docs/V917_HFW_PRIVATE_CLOCK.md','docs/V918_LUKE_MARKER_RECOVERY.md','docs/V919_GTA_CABIN_HISTORY.md','docs/V920_OSR_EYE_CANVAS.md','docs/V921_BENCHMARK_STABILITY.md','docs/V922_BASIC_FLOW_TESTS.md','docs/V923_OFR_TRIAL.md','docs/V924_AER_FRAMEGEN.md','docs/V925_AER_CONTINUITY.md','docs/V926_RDR2_LUKE_VULKAN.md','docs/V927_GTA_RUNTIME_DISCOVERY.md','docs/V928_CYBERPUNK_OSR_MOTION.md','docs/V929_RDR2_OSR_MOTION.md','docs/RDR2_MOTION_TIMING_TRIAL.md','docs/RDR2_EDGE_CAMERA_PHASE_TRIAL.md','scripts/Set-CrashDebug.ps1','docs/V927_AER_COST.md','docs/V928_AER_GUIDES.md','docs/V929_AER_NATIVE_TIMING.md','docs/V930_SWITCH_RECOVERY.md','docs/V960_NIGHTLY_ALIGNMENT.md','docs/V961_RIFE_NATIVE_PACING.md','docs/V962_RADEON_INTEGRATION.md','docs/V963_LUKE_AER_GUIDES.md','docs/V964_PRIVATE_LUKE_DLSSG.md','docs/V963_GUIDE_PUBLICATION_PRESSURE.md','docs/V965_NIGHTLY_ALIGNMENT.md','docs/V966_LUKE_GUIDE_OWNERSHIP.md','docs/V967_LUKE_OWNED_GUIDES.md','docs/V968_RIFE_AER_PACING.md','docs/V969_STATIC_PROJECTION.md','docs/V970_AER_STATIC_PROJECTION.md','docs/V971_AER_METER.md','docs/V972_AER_UI_PRIORITY.md','docs/V973_LUKE_EXECUTION_AND_DISCOVERY.md','docs/V974_AER_TOKEN_FIT.md','docs/V975_DLSSG_OUTPUT_CAPABILITY.md','docs/V976_AER_OPTICAL_HANDOFF.md','docs/V977_GLOBAL_FRAMEGEN_OFF.md','docs/V978_MARKER_AND_EYE_CANVAS.md','docs/V979_AER_DYNAMIC_CLIPPING.md','docs/V980_VULKAN_AER_MARKERS.md','docs/V981_RDR2_AER_HISTORY.md','docs/V982_HYBRID_OCCLUSION.md','docs/V984_NATIVE_MULTIFRAME.md','docs/V984_VDXR_MULTIFRAME.md','docs/V985_VDXR_OSR_MULTIFRAME.md','docs/NATIVE_MULTIFRAME_STATUS_TRIAL.md','docs/V985_RIFE_INSTALLER.md','docs/V986_NATIVE_MULTIFRAME_VRAM.md','docs/V987_NR_OUTPUT_PADDING.md')
foreach($optional in @('CREDITS.md','THIRD_PARTY.md')){if(Test-Path -LiteralPath (Join-Path $SourceDir $optional)){$documents+=$optional}}
$licenseRoot=Join-Path $SourceDir 'licenses'
foreach($file in Get-ChildItem -LiteralPath $licenseRoot -Recurse -File){$documents+='licenses/'+$file.FullName.Substring($licenseRoot.Length+1).Replace('\','/')}
$documents=@($documents|Sort-Object -Unique)
$tools=@('tools/update_rife_overlay.py','tools/Precompile-Rife.ps1','tools/precompile_rife.py','tools/Inspect-NrCapture.py','tools/Setup-RifeRuntime.ps1','tools/rife_archive.py','tools/rife_install_common.py','tools/build_rife_overlay_manifest.py')
$tools+=@('tools/install_rife_vulkan.py','tools/vulkan_compile.py','tools/precompile_rife_vulkan.py','tools/Test-RifeVulkan.ps1','tools/test_rife_vulkan.py')
$documents+='LEGGIMI-RADEON.txt'
if($StandaloneInstaller){$tools+=@('tools/Install-RifeVulkan.ps1','Install-RIFE-Vulkan.cmd')}
$documents+='docs/RIFE_VULKAN.md'
foreach($relative in $documents+$tools){if(-not (Test-Path -LiteralPath (Join-Path $SourceDir $relative))){throw "Missing distribution source file: $relative"}}
$name='OFXR-BRIDGE-0.5.1-v'+$Version
$stage=Join-Path $OutDir $name
$archive=Join-Path $OutDir ($name+'.zip')
if((Test-Path -LiteralPath $stage) -or (Test-Path -LiteralPath $archive)){throw 'Existing package is preserved. Choose another empty output directory.'}
$installerOutput=Join-Path $OutDir ('RIFE-Vulkan-Installer-V'+$Version)
if($StandaloneInstaller -and ((Test-Path -LiteralPath $installerOutput) -or (Test-Path -LiteralPath ($installerOutput+'.zip')))){throw 'Existing standalone installer is preserved. Choose another empty output directory.'}
$installerBuilder=Join-Path $SourceDir 'tools/package_rife_installer.py'
if($StandaloneInstaller){
    if(-not (Test-Path -LiteralPath $installerBuilder)){throw 'Missing shared standalone installer builder.'}
    $buildPython=(Get-Command python -ErrorAction Stop).Source
}
[IO.Directory]::CreateDirectory($stage)|Out-Null
foreach($file in $airframe.Keys){Copy-Relative (Join-Path $AirFrameSource $file) ('airframe/'+$file) $stage}
Copy-Relative (Join-Path $BuildDir 'native/rife_cuda/planes.ptx') 'airframe/planes.ptx' $stage
Copy-Relative (Join-Path $BuildDir 'native/rife_cuda/json/LICENSE.MIT') 'airframe/third_party/licenses/json.txt' $stage
foreach($relative in $binaries.Keys){Copy-Relative (Join-Path $release $binaries[$relative]) $relative $stage}
foreach($provider in $providers.Keys){Copy-Relative (Join-Path (Join-Path $release 'ofxr') $provider) ('ofxr/'+$provider) $stage}
foreach($relative in $documents+$tools){Copy-Relative (Join-Path $SourceDir $relative) $relative $stage}
Copy-Relative $manifestPath 'python/rife/overlay-manifest.json' $stage
foreach($item in $overlayFiles){Copy-Relative (Join-Path $appRoot $item.Name) ('python/rife/'+$item.Name) $stage}
foreach($item in $lock.msvc_crt.files){Copy-Relative (Join-Path $CrtSource $item.name) ('tools/rife-msvc-crt/'+$item.name) $stage}
$vulkanPayload=Join-Path $SourceDir 'rife-vulkan'
if(Test-Path -LiteralPath (Join-Path $vulkanPayload 'manifest.json')){
    foreach($item in $vulkanManifest.files.PSObject.Properties){
        $path=[IO.Path]::GetFullPath((Join-Path $vulkanPayload $item.Name))
        if(-not $path.StartsWith($vulkanPayload+[IO.Path]::DirectorySeparatorChar,[StringComparison]::OrdinalIgnoreCase) -or (Hash $path) -ne $item.Value){throw 'Radeon payload integrity mismatch.'}
        Copy-Relative $path ('rife-vulkan/'+$item.Name) $stage
    }
    Copy-Relative (Join-Path $vulkanPayload 'manifest.json') 'rife-vulkan/manifest.json' $stage
}
$sourceCommit='unavailable (source archive)'
if(Test-Path -LiteralPath (Join-Path $SourceDir '.git')){
    $sourceCommit=(& git -C $SourceDir rev-parse HEAD).Trim()
    if($LASTEXITCODE){throw 'Unable to identify the source commit.'}
}
$proof=[ordered]@{schema=1;version=$Version;source_commit=$sourceCommit;runtime_lock_sha256=(NormalizedHash $lockPath);overlay_sha256=(NormalizedHash $manifestPath);overlay_files=$overlayFiles.Count;crt_version=$lock.msvc_crt.version;crt_files=@($lock.msvc_crt.files).Count;crt_license_sha256=(Hash $crtLicense);crt_license_normalized_sha256=(NormalizedHash $crtLicense);providers=$providers;runtime_or_model_weights_bundled=$true;airframe_version="2.0.6+2.0.7-fp8";airframe_assets=$airframe;nvidia_installer=$false;authenticode_signing='Package only already-built/signed binaries; this helper never signs or modifies executable bytes.'}
$proof['integrated_vulkan_installer']=$true
$proof['vulkan_source_verified']=$true
$proof['vulkan_manifest_sha256']=Hash (Join-Path $vulkanPayload 'manifest.json')
$proof['standalone_installer_from_same_stage']=[bool]$StandaloneInstaller
$proof['managed_rife_destination']='%LOCALAPPDATA%/ofxr-bridge/RIFE/runtime'
$proof['development_switch_tools_bundled']=$false
[IO.File]::WriteAllText((Join-Path $stage 'BUILD_PROVENANCE.json'),($proof|ConvertTo-Json -Depth 8),[Text.UTF8Encoding]::new($false))
$files=@(Get-ChildItem -LiteralPath $stage -Recurse -File|Sort-Object FullName)
$hashes=[ordered]@{}
foreach($file in $files){
    $relative=$file.FullName.Substring($stage.Length+1).Replace('\','/')
    # Only the reviewed stock-OptiScaler sample is distributable. Personal game
    # settings and every other INI remain excluded from the public package.
    $privateIni=$file.Extension -eq '.ini' -and $relative -cne 'OptiScaler.ini'
    if($privateIni -or $file.Extension -in @('.pdb','.log','.csv','.whl','.pkl','.onnx','.engine','.pyc') -or $file.Name -eq 'nvngx_dlssnr.dll'){throw "Forbidden runtime/cache/model payload: $relative"}
    $hashes[$relative]=Hash $file.FullName
}
$lines=@($hashes.Keys|ForEach-Object{$hashes[$_]+'  '+$_})
[IO.File]::WriteAllText((Join-Path $stage 'SHA256SUMS.txt'),(($lines -join "`n")+"`n"),[Text.Encoding]::ASCII)
Add-Type -AssemblyName System.IO.Compression.FileSystem
Add-Type -AssemblyName System.IO.Compression
$output=[IO.File]::Open($archive,[IO.FileMode]::CreateNew,[IO.FileAccess]::Write,[IO.FileShare]::None)
$created=[IO.Compression.ZipArchive]::new($output,[IO.Compression.ZipArchiveMode]::Create,$false)
try{
    foreach($file in Get-ChildItem -LiteralPath $stage -Recurse -File|Sort-Object FullName){
        $relative=$file.FullName.Substring($stage.Length+1).Replace('\','/')
        $entry=$created.CreateEntry($name+'/'+$relative,[IO.Compression.CompressionLevel]::Optimal)
        $from=[IO.File]::OpenRead($file.FullName);$to=$entry.Open()
        try{$from.CopyTo($to)}finally{$from.Dispose();$to.Dispose()}
    }
}finally{$created.Dispose();$output.Dispose()}
$zip=[IO.Compression.ZipFile]::OpenRead($archive)
try{
    if(@($zip.Entries|Where-Object{-not $_.FullName.EndsWith('/')}).Count -ne $hashes.Count+1){throw 'ZIP file count differs from staged payload.'}
    foreach($relative in $hashes.Keys){
        $entry=$zip.GetEntry($name+'/'+$relative)
        if(-not $entry){throw "ZIP member missing: $relative"}
        $stream=$entry.Open();$algorithm=[Security.Cryptography.SHA256]::Create()
        try{$digest=([BitConverter]::ToString($algorithm.ComputeHash($stream))).Replace('-','').ToLowerInvariant()}finally{$stream.Dispose();$algorithm.Dispose()}
        if($digest -ne $hashes[$relative]){throw "ZIP verification failed: $relative"}
    }
}finally{$zip.Dispose()}
$archiveHash=Hash $archive
[IO.File]::WriteAllText(($archive+'.sha256'),($archiveHash+'  '+[IO.Path]::GetFileName($archive)+"`n"),[Text.Encoding]::ASCII)
Write-Host ('Package verified: '+$archive)
Write-Host ('SHA256: '+$archiveHash)
if($StandaloneInstaller){
    & $buildPython $installerBuilder --package $stage --output $installerOutput
    if($LASTEXITCODE -ne 0){throw 'Standalone installer build failed; the sealed main package was preserved.'}
    Write-Host 'Integrated and standalone Radeon installers were built from the same staged payload.'
}else{Write-Host 'OFXR ZIP with bundled AirFrameXR CUDA and the Radeon Vulkan installer.'}
