# Run once as administrator with -ClientAddress set to the Linux receiver's IPv4 address.
# Supply -LinuxUser to enable the provisioned, view-only SSH display transport.
[CmdletBinding()]
param([Parameter(Mandatory)][ipaddress]$ClientAddress,
      [ValidatePattern('^[a-z_][a-z0-9_-]{0,31}$')][string]$LinuxUser)
$ErrorActionPreference = 'Stop'
if ($ClientAddress.AddressFamily -ne [Net.Sockets.AddressFamily]::InterNetwork) {
    throw 'The receiver must have an IPv4 address.'
}
$eventSource = 'LAN Extended Display Boot'
if (-not [System.Diagnostics.EventLog]::SourceExists($eventSource)) {
    New-EventLog -LogName Application -Source $eventSource
}
$bootAction = {
    $ErrorActionPreference = 'Stop'
    $runId = [guid]::NewGuid().ToString('N')
    function Write-BootEvent($id, $detail, [DateTimeOffset]$at = [DateTimeOffset]::Now) {
        try {
            $message = "time=$($at.ToString('o')) run=$runId target=$target $detail"
            [Diagnostics.EventLog]::WriteEntry($eventSource, $message, [Diagnostics.EventLogEntryType]::Information, $id)
        } catch {
            Write-Warning "Could not write boot event $id. $_"
        }
    }

    function Test-ReceiverOnline {
        $udp = [Net.Sockets.UdpClient]::new()
        try {
            $udp.ExclusiveAddressUse = $false
            $udp.Client.SetSocketOption([Net.Sockets.SocketOptionLevel]::Socket, [Net.Sockets.SocketOptionName]::ReuseAddress, $true)
            # The Linux receiver sends its discovery reply to this fixed port.
            $udp.Client.Bind([Net.IPEndPoint]::new([Net.IPAddress]::Any, 17659))
            $probe = [Text.Encoding]::ASCII.GetBytes('LED_DISCOVER_V1;')
            [void]$udp.Send($probe, $probe.Length, $target, 17659)
            $timer = [Diagnostics.Stopwatch]::StartNew()
            $sender = [Net.IPEndPoint]::new([Net.IPAddress]::Any, 0)
            while ($timer.ElapsedMilliseconds -lt 2500) {
                $udp.Client.ReceiveTimeout = [Math]::Max(1, 2500 - [int]$timer.ElapsedMilliseconds)
                $reply = $udp.Receive([ref]$sender)
                if ($sender.Address.ToString() -eq $target -and
                    [Text.Encoding]::UTF8.GetString($reply).StartsWith('LED_CLIENT_V1;')) {
                    return [DateTimeOffset]::Now
                }
            }
        } catch [Net.Sockets.SocketException] {
            # Includes receive timeout and the network not being ready at boot.
        } finally {
            $udp.Dispose()
        }
        return $null
    }

    function Get-BootMonitor {
        $adapter = Get-PnpDevice -PresentOnly -Class Display |
            Where-Object FriendlyName -eq 'LED LAN Virtual Display Adapter'
        foreach ($monitor in Get-PnpDevice -PresentOnly -Class Monitor) {
            $parent = Get-PnpDeviceProperty -InstanceId $monitor.InstanceId -KeyName DEVPKEY_Device_Parent
            if ($monitor.Status -eq 'OK' -and $adapter -and $parent.Data -in $adapter.InstanceId) {
                $confirmedAt = [DateTimeOffset]::Now
                $detail = "Monitor present and OK instance=$($monitor.InstanceId)"
                $arrival = Get-PnpDeviceProperty -InstanceId $monitor.InstanceId -KeyName DEVPKEY_Device_LastArrivalDate -ErrorAction SilentlyContinue
                if ($arrival.Data -is [datetime]) {
                    $detail += " pnpArrival=$(([DateTimeOffset]$arrival.Data).ToString('o'))"
                }
                return [pscustomobject]@{ At = $confirmedAt; Detail = $detail }
            }
        }
    }
    $bootDir = Join-Path $env:ProgramFiles 'LAN Extended Display Boot'
    if ($linuxUser) { . (Join-Path $bootDir 'boot-video.ps1') }
    Write-BootEvent 4100 'Waiting for Linux receiver'
    $firstReply = $true
    $firstRequest = $true
    while (-not (Get-Process led_host_tray -ErrorAction SilentlyContinue)) {
        $replyAt = Test-ReceiverOnline
        if (-not $replyAt) {
            Start-Sleep -Seconds 3
            continue
        }
        if ($firstReply) {
            Write-BootEvent 4101 'First LED_CLIENT_V1 reply received' $replyAt
            $firstReply = $false
        }
        $create = $null
        $video = $null
        try {
            $create = [Threading.EventWaitHandle]::OpenExisting(
                'Global\LanExtendedDisplayCreateMonitor',
                [Security.AccessControl.EventWaitHandleRights]::Modify)
            if (Get-Process led_host_tray -ErrorAction SilentlyContinue) { break }
            if ($linuxUser) { $video = Start-BootVideo }
            if (Get-Process led_host_tray -ErrorAction SilentlyContinue) { break }
            if ($create.Set()) {
                if ($firstRequest) {
                    Write-BootEvent 4102 'Monitor creation requested'
                    $firstRequest = $false
                }
                if ($video) {
                    Watch-BootVideo $video ${function:Get-BootMonitor}
                    break
                }
                Start-Sleep -Seconds 3
                $monitor = Get-BootMonitor
                if ($monitor) {
                    Write-BootEvent 4103 $monitor.Detail $monitor.At
                    exit 0
                }
            }
        } catch [Threading.WaitHandleCannotBeOpenedException] {
            # The driver is still starting.
        } catch {
            Write-BootEvent 4106 "Retrying boot display. $($_.Exception.Message)"
        } finally {
            if ($video) { Stop-BootVideo $video }
            if ($create) { $create.Dispose() }
        }
        Start-Sleep -Seconds 5
    }
    Write-BootEvent 4104 'Tray running, handing over discovery'
}
# Keep the action in the task definition, independent of the workspace drive.
$source = "`$target = '$($ClientAddress.IPAddressToString)'`n`$eventSource = '$eventSource'`n`$linuxUser = '$LinuxUser'`n" + $bootAction.ToString()
$encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($source))
$action = New-ScheduledTaskAction -Execute "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe" -Argument "-NoProfile -NonInteractive -WindowStyle Hidden -EncodedCommand $encoded"
$principal = New-ScheduledTaskPrincipal -UserId 'S-1-5-19' -LogonType ServiceAccount -RunLevel Limited
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit ([TimeSpan]::Zero) -StartWhenAvailable -RestartCount 3 -RestartInterval (New-TimeSpan -Minutes 1)
Register-ScheduledTask -TaskName 'LAN Extended Display - Boot Monitor' -Action $action -Principal $principal -Settings $settings -Trigger (New-ScheduledTaskTrigger -AtStartup) -Description "Connect the LED monitor to the receiver at $ClientAddress at boot. The interactive tray takes over after sign-in." -Force
