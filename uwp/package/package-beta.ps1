# Package the two executables produced by the Linux cross-build on a Windows SDK host.
# Run from the repository root in a fresh build workspace.
$ErrorActionPreference = 'Stop'
$base = 'https://github.com/emelin2004/rpcs3-xbox/releases/download/v0.1.35.19'
$stage = New-Item -ItemType Directory -Path dist -Force
$upstream = Join-Path ([IO.Path]::GetTempPath()) ("rpcs3-graphics-" + [guid]::NewGuid() + ".appx")
try {
    Invoke-WebRequest "$base/RPCS3Xbox-0.1.35.19.appx" -OutFile $upstream
    if ((Get-FileHash $upstream).Hash -ne 'b403b944962b92f091072d97eef9b0c76966749ea85f4513c975931efe9ea87e') { throw 'Upstream graphics package checksum mismatch' }
    $xaml = Join-Path $stage.FullName 'Microsoft.UI.Xaml.2.8.appx'
    Invoke-WebRequest "$base/Microsoft.UI.Xaml.2.8.appx" -OutFile $xaml
    if ((Get-FileHash $xaml).Hash -ne '1421dba0b7f1da87e6ad52e17c25d38bcd2159bd7f91c85034cfa837238abaaa') { throw 'WinUI checksum mismatch' }

    python uwp/package/make_layout.py build/bin/rpcs3_uwp.exe . build/layout
    if ($LASTEXITCODE) { throw 'Package layout failed' }
    $archive = [IO.Compression.ZipFile]::OpenRead($upstream)
    try {
        foreach ($name in 'vulkan_dzn.dll','dxcompiler.dll','dxil.dll') {
            $entry = $archive.GetEntry($name)
            if (!$entry) { throw "Missing graphics runtime input $name" }
            [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, (Join-Path "$PWD/build/layout" $name))
        }
        foreach ($entry in $archive.Entries | Where-Object { $_.FullName -match '^[^/\\]*license[^/\\]*\.txt$' }) {
            [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, (Join-Path "$PWD/build/layout" $entry.Name))
        }
    } finally { $archive.Dispose() }
} finally {
    if (Test-Path -LiteralPath $upstream) { Remove-Item -LiteralPath $upstream }
}

$sdkRoot = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits/10/bin'
$sdk = Get-ChildItem $sdkRoot -Directory | Where-Object { Test-Path "$($_.FullName)/x64/makeappx.exe" } | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
if (!$sdk) { throw 'The Windows SDK packaging tools are missing' }
$appx = Join-Path $stage.FullName 'NexiaRPCS3-Xbox-Beta.appx'
& "$($sdk.FullName)/x64/makeappx.exe" pack /d "$PWD/build/layout" /p $appx /o
if ($LASTEXITCODE) { throw 'MakeAppx failed' }

$cert = New-SelfSignedCertificate -Type Custom -Subject 'CN=NexiaRPCS3Dev' -KeyUsage DigitalSignature -CertStoreLocation Cert:\CurrentUser\My -TextExtension @('2.5.29.37={text}1.3.6.1.5.5.7.3.3','2.5.29.19={text}CA=false')
try {
    & "$($sdk.FullName)/x64/signtool.exe" sign /fd SHA256 /s My /sha1 $cert.Thumbprint $appx
    if ($LASTEXITCODE) { throw 'AppX signing failed' }
    Export-Certificate -Cert $cert -FilePath (Join-Path $stage.FullName 'NexiaRPCS3-Dev.cer') | Out-Null
} finally {
    Remove-Item -LiteralPath "Cert:\CurrentUser\My\$($cert.Thumbprint)" -DeleteKey
}
$archive = [IO.Compression.ZipFile]::OpenRead($appx)
try {
    if (!$archive.GetEntry('AppxSignature.p7x')) { throw 'Missing package signature' }
    if ($archive.Entries | Where-Object { $_.Name -match '\.pup$' }) { throw 'Unexpected firmware in package' }
} finally { $archive.Dispose() }
# Optional PC companion, outside the signed Xbox application.
Copy-Item -LiteralPath 'uwp/share/NexiaGameShare.py' -Destination $stage.FullName
git rev-parse HEAD | Set-Content -LiteralPath (Join-Path $stage.FullName 'commit.txt')
