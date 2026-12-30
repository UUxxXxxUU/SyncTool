#requires -Version 5.1
# 极简远端控制脚本：仅负责通过 Schedule.Service + ADMIN$ 下发并拉起纯 C++ 原生 RrsMemAgent.exe（及可选 RrsMemHook64.dll）。
# 所有进程枚举、Layer 0/1、实时 ETW 与 Hook 采集均由原生 C++ RrsMemAgent.exe 完成。
$ErrorActionPreference = 'Stop'
$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
[Console]::InputEncoding = $utf8NoBom
[Console]::OutputEncoding = $utf8NoBom
$OutputEncoding = $utf8NoBom

$request = $null
$scheduler = $null
$folder = $null
$drive = $null
$probeJobName = 'RemoteReleaseSync_MemAgent_Enum'
$agentJobName = 'RemoteReleaseSync_MemAgent_Run'

function Send-Result([bool]$success, [string]$message, [object]$details = $null) {
    [Console]::WriteLine(([PSCustomObject]@{
        type = 'result'
        success = $success
        message = $message
        details = $details
        time = [DateTime]::UtcNow.ToString('o')
    } | ConvertTo-Json -Compress -Depth 8))
}

function Resolve-TroubleshootId([int]$win32Code, [string]$message) {
    if ($win32Code -in @(50, 1722) -or $message -match '0x80070032|0x800706BA|不支持该请求|RPC 服务器不可用') { return 'rpc_firewall_blocked' }
    if ($win32Code -eq 1219 -or $message -match 'Multiple connections to a server|不允许一个用户使用一个以上用户名|\b1219\b') { return 'credential_conflict_1219' }
    if ($win32Code -eq 5 -or $message -match '0x80070005|拒绝访问') { return 'access_denied_uac' }
    if ($win32Code -eq 1326 -or $message -match '0x8007052E|用户名或密码') { return 'bad_credentials' }
    if ($win32Code -in @(53, 67) -or $message -match '0x80070035|找不到网络路径') { return 'admin_share_unreachable' }
    return 'generic_remote_error'
}

function Test-Conflict1219($errRec) {
    if ($null -eq $errRec) { return $false }
    $ex = $errRec.Exception
    while ($null -ne $ex) {
        if (($ex.HResult -band 0xffff) -eq 1219) { return $true }
        if ($ex -is [System.ComponentModel.Win32Exception] -and $ex.NativeErrorCode -eq 1219) { return $true }
        if ($ex.Message -match 'Multiple connections to a server|不允许一个用户使用一个以上用户名|\b1219\b') { return $true }
        $ex = $ex.InnerException
    }
    return $false
}

function Read-RemoteFileRefresh([string]$dir, [string]$name, [bool]$force = $false) {
    $path = Join-Path $dir $name
    try {
        if ($force) {
            $null = [IO.Directory]::GetFiles($dir)
            if (-not [IO.File]::Exists($path)) { return $null }
            return [IO.File]::ReadAllText($path, [Text.Encoding]::UTF8)
        }
        $hits = [IO.Directory]::GetFiles($dir, $name)
        if ($hits.Length -eq 0) { return $null }
        return [IO.File]::ReadAllText($path, [Text.Encoding]::UTF8)
    } catch { return $null }
}

function Connect-AdminShare([string]$server, [pscredential]$credential) {
    $driveName = 'rrm' + [guid]::NewGuid().ToString('N').Substring(0, 8)
    $root = '\\' + $server + '\ADMIN$'
    try {
        return New-PSDrive -Name $driveName -PSProvider FileSystem -Root $root -Credential $credential -Scope Script
    } catch {
        if (-not (Test-Conflict1219 $_)) { throw }
        $d = New-PSDrive -Name $driveName -PSProvider FileSystem -Root $root -Scope Script
        if (-not [IO.Directory]::Exists((Join-Path $root 'Temp'))) {
            Remove-PSDrive -Name $d.Name -ErrorAction SilentlyContinue
            throw ('当前电脑已用其他非管理员账号连接到 ' + $server + '（错误 1219）。请先断开旧连接后重试。')
        }
        return $d
    }
}

function Stage-AgentBinaries([string]$destDir, [string]$agentExeSrc, [string]$hookDllSrc) {
    if ([string]::IsNullOrWhiteSpace($agentExeSrc) -or -not [IO.File]::Exists($agentExeSrc)) {
        throw ('本地缺少原生探针组件：' + $agentExeSrc)
    }
    $dstAgent = Join-Path $destDir 'RrsMemAgent.exe'
    $needCopy = $true
    if ([IO.File]::Exists($dstAgent)) {
        try {
            $sInfo = Get-Item -LiteralPath $agentExeSrc
            $dInfo = Get-Item -LiteralPath $dstAgent
            if ($sInfo.Length -eq $dInfo.Length -and [Math]::Abs(($sInfo.LastWriteTimeUtc - $dInfo.LastWriteTimeUtc).TotalSeconds) -lt 2) {
                $needCopy = $false
            }
        } catch { }
    }
    if ($needCopy) {
        Copy-Item -LiteralPath $agentExeSrc -Destination $dstAgent -Force
    }
    if (-not [string]::IsNullOrWhiteSpace($hookDllSrc)) {
        if (-not [IO.File]::Exists($hookDllSrc)) {
            throw ('本地缺少精准定位组件：' + $hookDllSrc)
        }
        $dstHook = Join-Path $destDir 'RrsMemHook64.dll'
        $needHookCopy = $true
        if ([IO.File]::Exists($dstHook)) {
            try {
                $hs = Get-Item -LiteralPath $hookDllSrc
                $hd = Get-Item -LiteralPath $dstHook
                if ($hs.Length -eq $hd.Length -and [Math]::Abs(($hs.LastWriteTimeUtc - $hd.LastWriteTimeUtc).TotalSeconds) -lt 2) {
                    $needHookCopy = $false
                }
            } catch { }
        }
        if ($needHookCopy) {
            Copy-Item -LiteralPath $hookDllSrc -Destination $dstHook -Force
        }
    }
}

function Stop-ExistingRemoteAgent([string]$baseUnc, $folder, [string]$agentJobName) {
    $txt = Read-RemoteFileRefresh $baseUnc 'active_run.json' $true
    if ($null -ne $txt) {
        try {
            $info = $txt | ConvertFrom-Json
            $oldId = [string]$info.run_id
            if ($oldId -match '^[a-zA-Z0-9_-]{1,80}$') {
                $oldDir = Join-Path $baseUnc $oldId
                $stTxt = Read-RemoteFileRefresh $oldDir 'status.json' $true
                $alreadyStopped = $false
                if ($null -ne $stTxt) {
                    try { $alreadyStopped = [bool](($stTxt | ConvertFrom-Json).stopped) } catch { }
                }
                if (-not $alreadyStopped -and [IO.Directory]::Exists($oldDir)) {
                    $cmdDir = Join-Path $oldDir 'commands'
                    [void][IO.Directory]::CreateDirectory($cmdDir)
                    $stopPayload = ([PSCustomObject]@{ command = 'stop_run'; reason = '远端会话切换或手动停止' } | ConvertTo-Json -Compress)
                    [IO.File]::WriteAllText((Join-Path $cmdDir '0000_remote_stop.json'), $stopPayload, $utf8NoBom)
                    $waitUntil = [DateTime]::UtcNow.AddSeconds(4)
                    while ([DateTime]::UtcNow -lt $waitUntil) {
                        Start-Sleep -Milliseconds 250
                        $stNow = Read-RemoteFileRefresh $oldDir 'status.json' $true
                        if ($null -ne $stNow) {
                            try {
                                if ([bool](($stNow | ConvertFrom-Json).stopped)) { break }
                            } catch { }
                        }
                    }
                }
            }
        } catch { }
        try { Remove-Item -LiteralPath (Join-Path $baseUnc 'active_run.json') -Force -ErrorAction SilentlyContinue } catch { }
    }
    try { $folder.DeleteTask($agentJobName, 0) } catch { }
}

try {
    $request = [Console]::In.ReadToEnd() | ConvertFrom-Json
    if ($null -eq $request -or $request.operation -notin @('enum_processes', 'probe_session', 'start_session', 'stop_session')) {
        throw '无效的远端监控控制操作。'
    }
    $server = [string]$request.server
    if ($server -notmatch '^[a-zA-Z0-9_.-]{1,253}$' -or $server.Contains('..')) { throw '目标主机名无效。' }
    if ([string]::IsNullOrWhiteSpace($request.username)) { throw '目标主机未保存管理员用户名。' }

    $account = [string]$request.username
    $user = $account
    $domain = $server
    if ($account.Contains('\')) {
        $parts = $account.Split('\', 2)
        $domain = if ($parts[0] -eq '.') { $server } else { $parts[0] }
        $user = $parts[1]
    } elseif ($account.Contains('@')) { $domain = '' }

    $scheduler = New-Object -ComObject 'Schedule.Service'
    $scheduler.Connect($server, $user, $domain, [string]$request.password)
    $folder = $scheduler.GetFolder('\')

    $secret = if ([string]::IsNullOrEmpty($request.password)) { New-Object System.Security.SecureString }
              else { ConvertTo-SecureString -String ([string]$request.password) -AsPlainText -Force }
    $credAccount = if ([string]::IsNullOrEmpty($domain)) { $user } else { $domain + '\' + $user }
    $credential = New-Object System.Management.Automation.PSCredential($credAccount, $secret)
    $drive = Connect-AdminShare $server $credential

    $baseUnc = '\\' + $server + '\ADMIN$\Temp\RemoteReleaseSync_MemMon'
    $baseLocal = '%SystemRoot%\Temp\RemoteReleaseSync_MemMon'
    if (-not [IO.Directory]::Exists($baseUnc)) { [void][IO.Directory]::CreateDirectory($baseUnc) }

    if ($request.operation -eq 'probe_session') {
        $txt = Read-RemoteFileRefresh $baseUnc 'active_run.json' $true
        if ($null -ne $txt) {
            $info = $txt | ConvertFrom-Json
            $statusDir = Join-Path $baseUnc ([string]$info.run_id)
            $stTxt = Read-RemoteFileRefresh $statusDir 'status.json' $true
            if ($null -ne $stTxt) {
                $st = $stTxt | ConvertFrom-Json
                if (-not [bool]$st.stopped) {
                    Send-Result $true '检测到远端正在运行的监控会话。' ([PSCustomObject]@{
                        active = $true
                        run_id = [string]$info.run_id
                        process_name = [string]$st.process_name
                        pid = [int]$st.pid
                        elapsed_sec = [double]$st.elapsed_sec
                        remote_unc = $statusDir
                    })
                    return
                }
            }
        }
        Send-Result $true '无活跃远端监控会话。' ([PSCustomObject]@{ active = $false })
        return
    }

    if ($request.operation -eq 'enum_processes') {
        $binUnc = Join-Path $baseUnc 'bin'
        [void][IO.Directory]::CreateDirectory($binUnc)
        Stage-AgentBinaries $binUnc ([string]$request.agent_exe) ''

        $outName = 'enum_' + [guid]::NewGuid().ToString('N').Substring(0, 12) + '.json'
        $outLocal = $baseLocal + '\' + $outName

        try { $folder.DeleteTask($probeJobName, 0) } catch { }
        $def = $scheduler.NewTask(0)
        $def.RegistrationInfo.Author = 'RemoteReleaseSync'
        $def.Principal.UserId = 'S-1-5-18'
        $def.Principal.LogonType = 5
        $def.Principal.RunLevel = 1
        $def.Settings.Enabled = $true
        $def.Settings.AllowDemandStart = $true
        $def.Settings.DisallowStartIfOnBatteries = $false
        $def.Settings.StopIfGoingOnBatteries = $false
        $act = $def.Actions.Create(0)
        $act.Path = $baseLocal + '\bin\RrsMemAgent.exe'
        $act.Arguments = '--enum-processes --out "' + $outLocal + '"'
        $act.WorkingDirectory = $baseLocal + '\bin'
        $job = $folder.RegisterTaskDefinition($probeJobName, $def, 6, 'S-1-5-18', $null, 5)
        $null = $job.Run($null)

        $deadline = [DateTime]::UtcNow.AddSeconds(20)
        $exitedAt = $null
        $jsonText = $null
        $lastCode = 0
        while ([DateTime]::UtcNow -lt $deadline) {
            $jsonText = Read-RemoteFileRefresh $baseUnc $outName ($null -ne $exitedAt)
            if ($null -ne $jsonText) { break }
            if ($job.State -notin @(2, 4) -and $job.LastRunTime.Year -ge 2000) {
                try { $lastCode = $job.LastTaskResult } catch { }
                if ($null -eq $exitedAt) { $exitedAt = [DateTime]::UtcNow }
                elseif (([DateTime]::UtcNow - $exitedAt).TotalSeconds -ge 6) { break }
            }
            Start-Sleep -Milliseconds 250
        }
        try { $folder.DeleteTask($probeJobName, 0) } catch { }
        try { Remove-Item -LiteralPath (Join-Path $baseUnc $outName) -Force } catch { }
        if ($null -eq $jsonText) {
            $hint = if ($lastCode -ne 0) { ('（任务返回码 0x{0:X8}）' -f ($lastCode -band 0xffffffff)) } else { '' }
            throw ('远端原生探针枚举进程超时或未返回结果' + $hint + '。')
        }
        $parsed = $jsonText | ConvertFrom-Json
        Send-Result $true '远端进程枚举完成。' ([PSCustomObject]@{ processes = @($parsed.processes) })
        return
    }

    if ($request.operation -eq 'stop_session') {
        Stop-ExistingRemoteAgent $baseUnc $folder $agentJobName
        Send-Result $true '已通知远端监控会话安全停止并清理任务。' ([PSCustomObject]@{ stopped = $true })
        return
    }

    if ($request.operation -eq 'start_session') {
        $runId = [string]$request.run_id
        if ($runId -notmatch '^[a-zA-Z0-9_-]{1,80}$') {
            throw '监控会话 ID 格式无效。'
        }
        Stop-ExistingRemoteAgent $baseUnc $folder $agentJobName

        $runUnc = Join-Path $baseUnc $runId
        $runLocal = $baseLocal + '\' + $runId
        [void][IO.Directory]::CreateDirectory($runUnc)
        [void][IO.Directory]::CreateDirectory((Join-Path $runUnc 'commands'))

        Stage-AgentBinaries $runUnc ([string]$request.agent_exe) ([string]$request.hook_dll)

        $cfg = [PSCustomObject]@{
            run_id = $runId
            target_name = [string]$request.target_name
            target_path = [string]$request.target_path
            initial_pid = [int]$request.initial_pid
            initial_start_ticks = [string]$request.initial_start_ticks
            sample_interval_sec = [int]$request.sample_interval_sec
            duration_hours = [int]$request.duration_hours
            layer1_interval_sec = [int]$request.layer1_interval_sec
            stack_engine = [string]$request.stack_engine
            hook_sample_bytes = [int64]$request.hook_sample_bytes
        }
        [IO.File]::WriteAllText((Join-Path $runUnc 'config.json'), ($cfg | ConvertTo-Json -Compress), $utf8NoBom)
        [IO.File]::WriteAllText((Join-Path $baseUnc 'active_run.json'), ([PSCustomObject]@{ run_id = $runId; started = [DateTime]::UtcNow.ToString('o') } | ConvertTo-Json -Compress), $utf8NoBom)

        $def = $scheduler.NewTask(0)
        $def.RegistrationInfo.Author = 'RemoteReleaseSync'
        $def.RegistrationInfo.Description = 'RemoteReleaseSync 原生内存泄漏监控探针任务。'
        $def.Principal.UserId = 'S-1-5-18'
        $def.Principal.LogonType = 5
        $def.Principal.RunLevel = 1
        $def.Settings.Enabled = $true
        $def.Settings.AllowDemandStart = $true
        $def.Settings.ExecutionTimeLimit = 'PT0S'
        $def.Settings.DisallowStartIfOnBatteries = $false
        $def.Settings.StopIfGoingOnBatteries = $false
        $act = $def.Actions.Create(0)
        $act.Path = $runLocal + '\RrsMemAgent.exe'
        $act.Arguments = '--run --workdir "' + $runLocal + '"'
        $act.WorkingDirectory = $runLocal
        $job = $folder.RegisterTaskDefinition($agentJobName, $def, 6, 'S-1-5-18', $null, 5)
        $null = $job.Run($null)
        Send-Result $true '远端原生探针已启动。' ([PSCustomObject]@{ remote_unc = $runUnc; run_id = $runId })
        return
    }
} catch {
    $failure = $_.Exception.GetBaseException()
    $msg = $failure.Message
    if ($null -ne $request -and -not [string]::IsNullOrEmpty($request.password)) {
        $msg = $msg.Replace([string]$request.password, '[已隐藏]')
    }
    $win32 = $failure.HResult -band 0xffff
    $srv = if ($null -ne $request -and $null -ne $request.server) { [string]$request.server } else { '' }
    Send-Result $false ('远端控制失败：' + $msg) ([PSCustomObject]@{
        error_code = $failure.HResult
        win32_error = $win32
        server = $srv
        troubleshoot_id = (Resolve-TroubleshootId $win32 $msg)
    })
} finally {
    if ($null -ne $drive) { Remove-PSDrive -Name $drive.Name -ErrorAction SilentlyContinue }
}
