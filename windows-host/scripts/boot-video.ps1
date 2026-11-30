# Loaded by the Local Service boot task from its installed Program Files directory.
function Start-BootProcess($path, $arguments, $redirectInput) {
    $info = New-Object Diagnostics.ProcessStartInfo
    $info.FileName = $path
    $info.WorkingDirectory = $bootDir
    $info.Arguments = $arguments
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.RedirectStandardInput = $redirectInput
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardError = $true
    [Diagnostics.Process]::Start($info)
}

function Stop-BootVideo($video) {
    # Serialize the handover after the final complete frame. An interrupted
    # stream can end mid-JPEG, so close cleanly between frames using the reader.
    if ($video.Reader -and $video.Ssh -and $video.Transfer -and
        (Get-Process led_host_tray -ErrorAction SilentlyContinue)) {
        try {
            $video.Reader.StandardInput.BaseStream.WriteByte(1)
            $video.Reader.StandardInput.BaseStream.Flush()
            if ($video.Transfer.Wait(1500)) {
                $video.Ssh.StandardInput.BaseStream.Close()
                [void]$video.Ssh.WaitForExit(1500)
            }
        } catch { Write-Verbose "Boot stream already disconnected. $_" }
    }
    foreach ($p in @($video.Ssh, $video.Reader)) {
        if ($p) {
            try {
                if (-not $p.HasExited) { $p.Kill() }
                [void]$p.WaitForExit(2000)
            } finally { $p.Dispose() }
        }
    }
}

function Start-BootVideo {
    $video = @{ Reader = $null; Ssh = $null }
    try {
        $video.Reader = Start-BootProcess (Join-Path $bootDir 'led_boot_frames.exe') '' $true
        $ready = $video.Reader.StandardError.ReadLineAsync()
        if (-not $ready.Wait(5000) -or $ready.Result -ne 'READY') {
            throw 'Virtual display frame interface is unavailable'
        }
        $sshArgs = '-T -F NUL -o BatchMode=yes -o IdentitiesOnly=yes -o StrictHostKeyChecking=yes ' +
            '-o ConnectTimeout=5 -o ServerAliveInterval=3 -o ServerAliveCountMax=2 ' +
            "-o UserKnownHostsFile=known_hosts -i identity/receiver $linuxUser@$target"
        $video.Ssh = Start-BootProcess "$env:SystemRoot\System32\OpenSSH\ssh.exe" $sshArgs $true
        $video.Errors = $video.Ssh.StandardError.ReadToEndAsync()
        $video.Ack = $video.Ssh.StandardOutput.ReadLineAsync()
        $video.Transfer = $video.Reader.StandardOutput.BaseStream.CopyToAsync($video.Ssh.StandardInput.BaseStream)
        return $video
    } catch {
        Stop-BootVideo $video
        throw
    }
}

function Watch-BootVideo($video, $probe) {
    $ps = [PowerShell]::Create()
    try {
        [void]$ps.AddScript($probe.ToString())
        $check = $ps.BeginInvoke()
        $displayed = $false
        $powerOff = $false
        $clock = [Diagnostics.Stopwatch]::StartNew()
        while (-not (Get-Process led_host_tray -ErrorAction SilentlyContinue)) {
            if ($check -and $check.IsCompleted) {
                $monitor = $ps.EndInvoke($check) | Select-Object -First 1
                if ($monitor) {
                    Write-BootEvent 4103 $monitor.Detail $monitor.At
                    $check = $null
                } else {
                    Start-Sleep -Milliseconds 500
                    $check = $ps.BeginInvoke()
                }
            }
            if ($video.Ack.IsCompleted) {
                $message = $video.Ack.Result
                if ($message -like 'DISPLAYED *' -and -not $displayed) {
                    Write-BootEvent 4105 "Linux painted first IDD frame. $message"
                    $displayed = $true
                } elseif ($message -like 'POWER *') {
                    $powerOff = $message -like 'POWER OFF *'
                    $clock.Restart()
                    Write-BootEvent 4107 "Linux display power response. $message"
                }
                if ($null -ne $message) { $video.Ack = $video.Ssh.StandardOutput.ReadLineAsync() }
            }
            if ($video.Ssh.HasExited -or $video.Transfer.IsCompleted -or $video.Reader.HasExited) {
                $detail = if ($video.Errors.IsCompleted) { $video.Errors.Result.Trim() } else { 'Frame stream ended' }
                throw "Boot video disconnected. $detail"
            }
            if (-not $displayed -and -not $powerOff -and $clock.Elapsed.TotalSeconds -gt 35) { throw 'No Linux first-frame acknowledgement' }
            Start-Sleep -Milliseconds 200
        }
    } finally {
        $ps.Stop()
        $ps.Dispose()
    }
}
