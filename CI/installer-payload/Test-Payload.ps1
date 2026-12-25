param([Parameter(Mandatory)][string]$Fixture)
$ErrorActionPreference = 'Stop'
$root = Join-Path $env:TEMP ('selive-layout-' + [guid]::NewGuid().ToString('N'))
$module = 'obs-streamelements-core'
$principal = [Security.Principal.WindowsIdentity]::GetCurrent()
if (!(New-Object Security.Principal.WindowsPrincipal($principal)).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run this scratch-directory test in an elevated disposable Windows environment'
}

function New-ProtectedDirectory($Path, $Owner = 'BA', $UsersExtra = '') {
    New-Item -ItemType Directory -Force $Path | Out-Null
    $sd = [Security.AccessControl.DirectorySecurity]::new()
    $sd.SetSecurityDescriptorSddlForm(
        "O:${Owner}G:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)$UsersExtra")
    Set-Acl -LiteralPath $Path -AclObject $sd
}

function Invoke-Fixture([string]$Mode, [string]$Expected = '') {
    $logDirectory = Join-Path $root ('log-' + [guid]::NewGuid().ToString('N'))
    New-ProtectedDirectory $logDirectory
    $output = & $exe $Mode $obs $programData $logDirectory
    $exitCode = $LASTEXITCODE
    $log = Get-Content -Raw -Encoding Unicode (Join-Path $logDirectory 'payload.log')
    if ($log -notmatch '\d{4}-\d{2}-\d{2}T.*Z Payload layout=' -or
        ($Expected -and $log -notmatch $Expected)) {
        throw 'The persistent helper log did not record the layout and failure'
    }
    $output | Out-Host
    if ($Expected) {
        if ($exitCode -eq 0 -or ($output -join "`n") -notmatch $Expected) {
            throw "$Mode did not reject the unsafe directory for the expected reason"
        }
    } elseif ($exitCode -ne 0) {
        throw "$Mode failed (exit $exitCode)"
    }
}

function Has-File([string]$Path) {
    if (!(Test-Path -LiteralPath $Path -PathType Leaf)) { throw "Missing $Path" }
}

function Missing-Path([string]$Path) {
    if (Test-Path -LiteralPath $Path) { throw "Unexpected $Path" }
}

New-ProtectedDirectory $root
try {
    $tools = Join-Path $root 'tools'
    New-ProtectedDirectory $tools
    $exe = Join-Path $tools 'fixture.exe'
    Copy-Item -LiteralPath $Fixture -Destination $exe
    $sourceData = Join-Path $tools 'payload\data'
    New-Item -ItemType Directory -Force $sourceData | Out-Null
    Set-Content -LiteralPath (Join-Path $tools "payload\$module.dll") 'module fixture'
    Set-Content -LiteralPath (Join-Path $tools 'payload\sentry-crash.exe') 'helper fixture'
    Set-Content -LiteralPath (Join-Path $sourceData 'asset.txt') 'data fixture'

    $obs = Join-Path $root 'OBS Studio'
    New-ProtectedDirectory $obs
    $oldBin = Join-Path $obs 'obs-plugins\64bit'
    $oldData = Join-Path $obs "data\obs-plugins\$module"
    New-Item -ItemType Directory -Force $oldBin,(Split-Path $oldData) | Out-Null
    # Keep the protected ACL explicit for all of the legacy directories.
    New-ProtectedDirectory (Join-Path $obs 'obs-plugins')
    New-ProtectedDirectory $oldBin
    New-ProtectedDirectory (Join-Path $obs 'data')
    New-ProtectedDirectory (Split-Path $oldData)
    $programData = Join-Path $root 'FakeProgramData'
    New-ProtectedDirectory $programData
    $sharedObs = Join-Path $programData 'obs-studio'
    $sharedPlugins = Join-Path $sharedObs 'plugins'
    $new = Join-Path $sharedPlugins $module

    'OBS 32 legacy: no shared OBS tree required or created'
    Invoke-Fixture legacy
    Has-File (Join-Path $oldBin "$module.dll")
    Has-File (Join-Path $oldData 'asset.txt')
    Missing-Path $sharedObs

    'OBS 33 modern: shared owner differs; Users may create siblings'
    New-ProtectedDirectory $sharedObs $principal.User.Value '(A;;0x4;;;BU)'
    New-ProtectedDirectory $sharedPlugins $principal.User.Value '(A;;0x4;;;BU)'
    $other = Join-Path $sharedPlugins 'other-obs-plugin'
    New-ProtectedDirectory $other
    Set-Content -LiteralPath (Join-Path $other 'sentinel.txt') 'leave this alone'
    $sharedAclBefore = (Get-Acl -LiteralPath $sharedObs).Sddl
    'Only modern migration may retire a writable legacy DLL'
    $legacy = Join-Path $oldBin "$module.dll"
    & icacls.exe $legacy /grant '*S-1-5-32-545:(M)' | Out-Null
    if ($LASTEXITCODE) { throw 'Could not set the writable legacy DLL fixture ACL' }
    Set-Content -LiteralPath $legacy 'obsolete writable DLL'
    $sibling = Join-Path $oldBin 'unrelated.dll'
    Set-Content -LiteralPath $sibling 'unrelated plug-in'
    Invoke-Fixture legacy 'can modify or replace obs-streamelements-core.dll'
    # Build 1191 failed on this directory after accepting the writable DLL.
    New-ProtectedDirectory $oldData 'BA' '(A;;0x10116;;;AU)'
    $oldAcl = (Get-Acl -LiteralPath $oldData).Sddl
    Set-Content -LiteralPath (Join-Path $oldData 'asset.txt') 'legacy-only contents'
    $aliases = @('obs-streamelements.dll', 'obs-streamelements_qt5.dll',
        "$($module)_qt5.dll", 'obs-streamelements_qt6.dll', "$($module)_qt6.dll")
    $support = @("$module.pdb", 'obs-streamelements-set-machine-config.exe',
        'obs-streamelements-set-machine-config.pdb', "$module-streamelements-restore-script-host.exe",
        "$module-streamelements-restore-script-host.pdb", 'sentry-crash.exe', 'se-crash-wer.dll',
        'sentry-wer.dll', "$module.qt6.dymod", "$module.dll.selive-old")
    foreach ($name in ($aliases + $support)) {
        $path = Join-Path $oldBin $name
        Set-Content -LiteralPath $path "old $name"
        & icacls.exe $path /grant '*S-1-5-11:(M)' | Out-Null
        if ($LASTEXITCODE) { throw "Could not set writable fixture ACL on $name" }
    }
    # Even an exclusively locked PDB must not prevent migration.
    $hold = [IO.File]::Open((Join-Path $oldBin "$module.pdb"), 'Open', 'Read', 'None')
    try { Invoke-Fixture modern } finally { $hold.Dispose() }
    foreach ($name in $aliases) { Missing-Path (Join-Path $oldBin $name) }
    foreach ($name in $support) {
        if ((Get-Content -LiteralPath (Join-Path $oldBin $name)) -ne "old $name") {
            throw "Migration changed legacy support file $name"
        }
    }
    Has-File (Join-Path $new "$module.dll")
    if ((Get-Content -LiteralPath (Join-Path $new "$module.dll")) -ne 'module fixture' -or
        (Get-Content -LiteralPath $sibling) -ne 'unrelated plug-in') {
        throw 'Migration published the wrong DLL or modified an unrelated plug-in'
    }
    if ((Get-Content -LiteralPath (Join-Path $new 'data\asset.txt')) -ne 'data fixture' -or
        (Get-Content -LiteralPath (Join-Path $oldData 'asset.txt')) -ne 'legacy-only contents' -or
        (Get-Acl -LiteralPath $oldData).Sddl -ne $oldAcl) {
        throw 'Migration did not preserve legacy data and install fresh packaged data'
    }
    Missing-Path (Join-Path $oldBin "$module.dll")
    if ((Get-Acl -LiteralPath $sharedObs).Sddl -ne $sharedAclBefore) {
        throw 'Setup changed the ACL or owner of the shared OBS directory'
    }
    Has-File (Join-Path $other 'sentinel.txt')

    'Modern upgrade and locked legacy rollback'
    Invoke-Fixture modern
    $legacy = Join-Path $oldBin "$module.dll"
    Set-Content -LiteralPath $legacy 'locked module'
    $hold = [IO.File]::Open($legacy, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
    try { Invoke-Fixture modern 'Win32 32' } finally { $hold.Dispose() }
    Has-File (Join-Path $new "$module.dll")
    Has-File $legacy
    Invoke-Fixture modern
    Missing-Path $legacy

    'Downgrade to supported OBS 32, then remove the managed payload'
    # Legacy installation still validates the directory it must replace.
    Invoke-Fixture legacy 'can modify or replace obs-streamelements-core'
    New-ProtectedDirectory $oldData
    # Reset writable support fixtures before exercising legacy replacement.
    foreach ($name in $support) { Remove-Item -LiteralPath (Join-Path $oldBin $name) }
    Invoke-Fixture legacy
    Missing-Path $new
    Has-File $legacy
    Invoke-Fixture remove
    Missing-Path $legacy
    Missing-Path $oldData
    Has-File (Join-Path $other 'sentinel.txt')

    'Reject a parent that allows deleting the SE.Live child'
    New-ProtectedDirectory $sharedPlugins $principal.User.Value '(A;;0x40;;;BU)'
    Invoke-Fixture modern 'can modify or replace parent'
    Missing-Path $new

    'Reject a redirected component without writing to its target'
    $alternateRoot = Join-Path $root 'RedirectedProgramData'
    $target = Join-Path $root 'JunctionTarget'
    New-ProtectedDirectory $alternateRoot
    New-ProtectedDirectory $target
    $junction = Join-Path $alternateRoot 'obs-studio'
    New-Item -ItemType Junction -Path $junction -Target $target | Out-Null
    try {
        $programData = $alternateRoot
        Invoke-Fixture modern 'Win32 (5|1920|439[0-9])|redirected'
        Missing-Path (Join-Path $target 'plugins')
    } finally {
        [IO.Directory]::Delete($junction)
    }

    'PASS: handle-relative installation, upgrade, removal, and rejection tests'
} finally {
    Remove-Item -LiteralPath $root -Recurse -Force
}

# The last native command is an intentional negative test. PowerShell's
# GitHub Actions wrapper otherwise uses that fixture exit code for the step.
$global:LASTEXITCODE = 0
