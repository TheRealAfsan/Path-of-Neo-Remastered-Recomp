# UWP PORT: packs and signs the Xbox app (build-uwp.bat runs this).
# The finished package holds code made from your own disc: it is for your own console. Do not share it.
param([string]$Version = '1.0.0.0')
$ErrorActionPreference = 'Stop'
$game = Split-Path $PSScriptRoot
$build = "$game\out\build\uwp"; $files = "$game\out\uwp-package"; $key = "$game\out\uwp-key"
$kit = $env:WindowsSdkDir.TrimEnd('\'); $sdk = $env:WindowsSDKVersion.TrimEnd('\')
$tools = "$kit\bin\$sdk\x64"
New-Item -ItemType Directory -Force $files, $key | Out-Null
Copy-Item "$PSScriptRoot\package\*" $files -Recurse -Force
foreach ($n in 'PathOfNeoRemastered.exe', 'PathOfNeoRemastered.dll', 'pon_shaders.manifest') { Copy-Item "$build\$n" $files -Force }
Copy-Item "$kit\Redist\D3D\x64\d3dcompiler_47.dll" $files -Force

# FSR, when AMD's FidelityFX SDK is in deps\fidelityfx: its signed upscaler and the Visual C++ files that DLL needs.
# amd_fidelityfx_upscaler_315.dll is optional: the 3.1.5 upscaler from an older SDK under that name, tried if the first does not load.
$ffx = "$game\..\deps\fidelityfx\Kits\FidelityFX\signedbin"
if (Test-Path "$ffx\amd_fidelityfx_upscaler_dx12.dll") {
    foreach ($n in 'dx12', '315') {
        $dll = "$ffx\amd_fidelityfx_upscaler_$n.dll"
        if (Test-Path $dll) { Copy-Item $dll $files -Force }
    }
    $crt = Get-ChildItem "$env:VCToolsRedistDir\x64" -Directory -Filter 'Microsoft.VC*.CRT' | Select-Object -First 1
    foreach ($n in 'msvcp140.dll', 'vcruntime140.dll', 'vcruntime140_1.dll') { Copy-Item "$($crt.FullName)\$n" $files -Force }
} else { 'FidelityFX SDK not found: this package has no FSR' }

$manifest = [IO.File]::ReadAllText("$files\AppxManifest.xml")
[IO.File]::WriteAllText("$files\AppxManifest.xml", [regex]::Replace($manifest, '(<Identity [^>]*Version=")[\d.]+', "`${1}$Version"))

# a signing key of your own, made once
$pfx = "$key\test.pfx"
if (-not (Test-Path $pfx)) {
    $ns = 'Security.Cryptography.X509Certificates'
    $rsa = [Security.Cryptography.RSA]::Create(2048)
    $r = New-Object "$ns.CertificateRequest" 'CN=PathOfNeoRemastered', $rsa, ([Security.Cryptography.HashAlgorithmName]::SHA256), ([Security.Cryptography.RSASignaturePadding]::Pkcs1)
    $r.CertificateExtensions.Add((New-Object "$ns.X509BasicConstraintsExtension" $false, $false, 0, $true))
    $r.CertificateExtensions.Add((New-Object "$ns.X509KeyUsageExtension" ([Security.Cryptography.X509Certificates.X509KeyUsageFlags]::DigitalSignature), $true))
    $use = New-Object Security.Cryptography.OidCollection
    [void]$use.Add((New-Object Security.Cryptography.Oid '1.3.6.1.5.5.7.3.3'))
    $r.CertificateExtensions.Add((New-Object "$ns.X509EnhancedKeyUsageExtension" $use, $true))
    $c = $r.CreateSelfSigned([DateTimeOffset]::Now.AddDays(-1), [DateTimeOffset]::Now.AddYears(5))
    [IO.File]::WriteAllBytes($pfx, $c.Export('Pfx'))
}
$out = "$game\out\PathOfNeoRemastered-Xbox-$Version.appx"
& "$tools\makeappx.exe" pack /o /d $files /p $out | Select-Object -Last 1
if ($LASTEXITCODE) { throw 'makeappx failed' }
& "$tools\signtool.exe" sign /fd SHA256 /f $pfx $out | Select-Object -Last 1
if ($LASTEXITCODE) { throw 'signtool failed' }
"Your app: $out"