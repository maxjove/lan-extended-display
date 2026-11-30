# Run as administrator after updating the IDD. ReceiverHost must already be
# trusted in OpenSSH and identify the same Linux machine as ClientAddress.
[CmdletBinding()]
param([Parameter(Mandatory)][ipaddress]$ClientAddress,
      [Parameter(Mandatory)][ValidatePattern('^[\w.-]+$')][string]$ReceiverHost,
      [Parameter(Mandatory)][string]$FrameReader,
      [string]$SigningThumbprint,
      [switch]$PrepareOnly)
$ErrorActionPreference = 'Stop'
$ssh = "$env:SystemRoot\System32\OpenSSH\ssh.exe"
$scp = "$env:SystemRoot\System32\OpenSSH\scp.exe"
$options = @('-o','BatchMode=yes','-o','StrictHostKeyChecking=yes','-o','ConnectTimeout=6')
$linuxUser = (& $ssh -n @options $ReceiverHost 'id -un')
if ($LASTEXITCODE -ne 0 -or $linuxUser -notmatch '^[a-z_][a-z0-9_-]{0,31}$') { throw 'Cannot verify Linux account' }
$linuxHome = (& $ssh -n @options $ReceiverHost 'pwd -P')
if ($LASTEXITCODE -ne 0 -or $linuxHome -notmatch '^/[-a-zA-Z0-9_/]+$') { throw 'Cannot resolve receiver directory' }
$hostKey = (& $ssh -n @options $ReceiverHost 'cat /etc/ssh/ssh_host_ed25519_key.pub')
if ($LASTEXITCODE -ne 0 -or $hostKey -notmatch '^ssh-ed25519 [A-Za-z0-9+/=]+( |$)') { throw 'Missing pinned SSH host key' }
$bootDir = Join-Path $env:ProgramFiles 'LAN Extended Display Boot'
$identityDir = Join-Path $bootDir 'identity'
[void](New-Item -ItemType Directory -Force -Path $identityDir)
# No ordinary user can replace the scheduled payload or read its SSH identity.
& icacls.exe $identityDir /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F' '*S-1-5-19:(OI)(CI)RX' | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'Could not protect SSH key directory' }
$identity = Join-Path $identityDir 'receiver'
if (-not (Test-Path -LiteralPath $identity)) {
    $gen = Start-Process "$env:SystemRoot\System32\OpenSSH\ssh-keygen.exe" -WindowStyle Hidden -Wait -PassThru -ArgumentList ('-q -t ed25519 -N "" -C led-boot-display -f "{0}"' -f $identity)
    if ($gen.ExitCode -ne 0) { throw 'SSH key generation failed' }
}
$keyAcl = New-Object Security.AccessControl.FileSecurity
$keyAcl.SetSecurityDescriptorSddlForm('O:BAG:SYD:P(A;;FA;;;BA)(A;;FA;;;SY)(A;;FR;;;LS)')
Set-Acl -LiteralPath $identity -AclObject $keyAcl
$pub = (Get-Content -LiteralPath "$identity.pub" -Raw).Trim()
if ($pub -notmatch '^ssh-ed25519 [A-Za-z0-9+/=]+ led-boot-display$') { throw 'Unexpected boot key' }
$receiverDir = "$linuxHome/.local/lib/lan-extended-display"
& $ssh -n @options $ReceiverHost "mkdir -p '$receiverDir'"
if ($LASTEXITCODE -ne 0) { throw 'Cannot create receiver directory' }
$receiverScript = (Resolve-Path "$PSScriptRoot/../../linux-client/scripts/boot-display.py").Path
& $scp @options $receiverScript ("${ReceiverHost}:$receiverDir/boot-display.tmp")
if ($LASTEXITCODE -ne 0) { throw 'Could not copy Linux receiver' }
# The dedicated identity can only paint frames. No forwarding, PTY or shell.
$keyLine = 'restrict,command="/usr/bin/python3 -I ' + $receiverDir + '/boot-display.py" ' + $pub
$remote = "set -e; chmod 600 '$receiverDir/boot-display.tmp'; mv -f '$receiverDir/boot-display.tmp' '$receiverDir/boot-display.py'; umask 077; mkdir -p ~/.ssh; touch ~/.ssh/authorized_keys; grep -qxF '$keyLine' ~/.ssh/authorized_keys || printf '%s\n' '$keyLine' >> ~/.ssh/authorized_keys"
$encodedCommand = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($remote))
& $ssh -n @options $ReceiverHost "printf %s $encodedCommand | base64 -d | sh"
if ($LASTEXITCODE -ne 0) { throw 'Could not authorize receiver-only identity' }
[IO.File]::WriteAllText((Join-Path $bootDir 'known_hosts'), "$($ClientAddress.IPAddressToString) $hostKey`n", [Text.Encoding]::ASCII)
Copy-Item -LiteralPath $FrameReader -Destination (Join-Path $bootDir 'led_boot_frames.exe') -Force
Copy-Item -LiteralPath "$PSScriptRoot/boot-video.ps1" -Destination $bootDir -Force
$installedScript = Join-Path $bootDir 'boot-video.ps1'
if ($SigningThumbprint) {
    $cert = Get-Item -LiteralPath "Cert:\LocalMachine\My\$SigningThumbprint"
    $signature = Set-AuthenticodeSignature -FilePath $installedScript -Certificate $cert -HashAlgorithm SHA256
    if ($signature.Status -ne 'Valid') { throw "Boot script signature: $($signature.Status)" }
}
if (-not $PrepareOnly) {
    & "$PSScriptRoot/install-boot-monitor.ps1" -ClientAddress $ClientAddress -LinuxUser $linuxUser
}
