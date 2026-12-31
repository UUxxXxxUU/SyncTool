$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false)

function Get-VsProjects($items) {
    foreach ($item in $items) {
        if (!$item) { continue }
        if ($item.Kind -eq '{66A26720-8FB5-11D2-AA7E-00C04F688DDE}') {
            foreach ($child in $item.ProjectItems) {
                if ($child.SubProject) { Get-VsProjects @($child.SubProject) }
            }
        } elseif ($item.FullName -like '*.vcxproj') {
            $item
        }
    }
}

function Get-VsOptions($project, $startup) {
    $activeName = ''
    try {
        $active = $project.ConfigurationManager.ActiveConfiguration
        if ($active) { $activeName = "$($active.ConfigurationName)|$($active.PlatformName)" }
    } catch {
        # 未映射到当前解决方案配置的项目仍允许手动选择配置。
        $activeName = ''
    }
    $options = @()
    foreach ($config in $project.Object.Configurations) {
        $parts = $config.Name -split '\|', 2
        if ($parts.Count -ne 2) { continue }
        $output = $config.Evaluate('$(OutDir)')
        if ($output -and ![IO.Path]::IsPathRooted($output)) {
            $output = [IO.Path]::Combine([IO.Path]::GetDirectoryName($project.FullName), $output)
        }
        $deployDir = ''
        try {
            $remoteRule = $config.Rules.Item('WindowsRemoteDebugger')
            if ($remoteRule) {
                $rawDeploy = $remoteRule.GetUnevaluatedPropertyValue('DeploymentDirectory')
                if ($null -ne $rawDeploy) { $deployDir = [string]$rawDeploy }
            }
        } catch {
            $deployDir = ''
        }
        $options += @{
            name = $config.Name
            output = $output
            exe = ([int]$config.ConfigurationType -eq 1)
            deploymentDirectory = $deployDir
        }
    }
    return @{
        path = $project.FullName
        id = $project.UniqueName
        startup = ($startup.Count -eq 1 -and $startup -contains $project.UniqueName)
        active = $activeName
        options = $options
    }
}

function Get-StartupProject($solution) {
    $ids = @($solution.SolutionBuild.StartupProjects)
    if ($ids.Count -ne 1) { return }
    try {
        $project = $solution.Item($ids[0])
        if ($project.UniqueName -eq $ids[0] -and $project.FullName -like '*.vcxproj') { return $project }
    } catch {}
    # 解决方案文件夹下的项目有时无法直接按唯一名称访问。
    $projects = @(Get-VsProjects $solution.Projects | Where-Object { $_.UniqueName -eq $ids[0] })
    if ($projects.Count -eq 1) { return $projects[0] }
}

function Get-StartupExe($solution) {
    $p = Get-StartupProject $solution
    if (!$p) { return '' }
    $a = $p.ConfigurationManager.ActiveConfiguration
    $c = $p.Object.Configurations.Item("$($a.ConfigurationName)|$($a.PlatformName)")
    if ([int]$c.ConfigurationType -eq 1) {
        return [IO.Path]::GetFileName($c.Evaluate('$(TargetFileName)'))
    }
    return ''
}

function Invoke-RemoteDebug($dte, $request) {
    $dbg = $dte.Debugger
    if ($dbg.CurrentMode -ne 1 -or $dte.Solution.SolutionBuild.BuildState -eq 2) {
        throw 'VS 正在编译或调试，请结束后重试。'
    }
    if (!$request.server) { throw '缺少远程主机名。' }
    # 默认 COM 接口不公开 Debugger2，使用所选 VS 自带的类型信息调用扩展接口。
    try {
        $dll = Join-Path (Split-Path $dte.FullName) 'PublicAssemblies\Microsoft.VisualStudio.Interop.dll'
        $asm = [Reflection.Assembly]::LoadFrom($dll)
        $debugger = $asm.GetType('EnvDTE80.Debugger2', $true)
        $ports = $debugger.GetProperty('Transports').GetValue($dbg, $null)
        $collection = $asm.GetType('EnvDTE80.Transports', $true)
        $id = $asm.GetType('EnvDTE80.Transport', $true).GetProperty('ID')
        $attach = $asm.GetType('EnvDTE80.Process2', $true).GetMethod('Attach2')
        $port = $null
        $count = $collection.GetProperty('Count').GetValue($ports, $null)
        for ($i = 1; $i -le $count; $i++) {
            $item = $collection.GetMethod('Item').Invoke($ports, @($i))
            if ($id.GetValue($item, $null) -eq '{3B476D38-A401-11D2-AAD4-00C04F990171}') {
                $port = $item
                break
            }
        }
    } catch { throw "无法读取 VS 调试接口。$($_.Exception.GetBaseException().Message)" }
    if (!$port -or !$attach) { throw '未找到无身份验证的远程调试接口，请检查 VS 调试组件。' }
    $target = ''
    try { $target = Get-StartupExe $dte.Solution } catch { $target = '' }
    $rows = New-Object Collections.ArrayList
    $selected = $null
    $matches = 0
    try {
        $processes = $debugger.GetMethod('GetProcesses').Invoke($dbg, @($port, [string]$request.server))
        $type = $asm.GetType('EnvDTE.Processes', $true)
        $total = $type.GetProperty('Count').GetValue($processes, $null)
        $getItem = $type.GetMethod('Item')
        for ($i = 1; $i -le $total; $i++) {
            $proc = $getItem.Invoke($processes, @($i))
            $number = [int]$proc.ProcessID
            if ($request.action -eq 'attach' -and !$request.quick -and $number -ne $request.number) { continue }
            $path = [string]$proc.Name
            if (!$path -or $number -le 0) { continue }
            $name = [IO.Path]::GetFileName($path)
            $match = $target -and ($name -eq $target)
            if ($match) { $matches++ }
            if ($request.action -eq 'list') {
                [void]$rows.Add(@{ path=$path; name=$name; number=$number; recommended=[bool]$match })
            } elseif ($number -eq $request.number -and $path -eq $request.path) {
                $selected = $proc
                if (!$request.quick) { break }
            }
        }
    } catch { throw "读取远程进程失败，请检查 msvsmon、连接模式和防火墙。$($_.Exception.GetBaseException().Message)" }
    if ($request.action -eq 'list') { return @{ rows=$rows; target=$target } }
    if (!$selected -or ($request.quick -and ($matches -ne 1 -or [IO.Path]::GetFileName($request.path) -ne $target))) {
        throw '目标进程或启动项目已变化，请刷新后重新选择。'
    }
    if ($dbg.CurrentMode -ne 1 -or $dte.Solution.FullName -ne $request.solution) { throw 'VS 状态已变化，请刷新。' }
    # 原生调试引擎 GUID 不依赖 VS 界面语言。
    try { [void]$attach.Invoke($selected, @('{3B476D35-A401-11D2-AAD4-00C04F990171}')) }
    catch { throw "附加失败。$($_.Exception.GetBaseException().Message)" }
    try { [void]$dte.MainWindow.Activate() } catch {}
    return @{ attached=$true }
}

function Set-VsDebug($dte, $project, $request) {
    if (!$dte.Solution.SolutionBuild -or $dte.Solution.SolutionBuild.BuildState -eq 2 -or $dte.Debugger.CurrentMode -ne 1) {
        throw 'VS 正在编译或调试，请结束后重试。'
    }
    if (!$project.Saved) { throw '目标项目有未保存的修改，请先在 VS 中保存。' }
    $config = $project.Object.Configurations.Item($request.config)
    if ($config.Name -ne $request.config -or [int]$config.ConfigurationType -ne 1) {
        throw '请选择有效的可执行程序配置。'
    }
    $remote = $config.Rules.Item('WindowsRemoteDebugger')
    $general = $config.Rules.Item('DebuggerGeneralProperties')
    $values = [ordered]@{
        RemoteDebuggerCommand = $request.command
        RemoteDebuggerWorkingDirectory = $request.directory
        RemoteDebuggerServerName = $request.server
        RemoteDebuggerConnection = $request.connection
        DebuggerFlavor = 'WindowsRemoteDebugger'
    }
    if ($request.PSObject.Properties['setDeployment'] -and [bool]$request.setDeployment) {
        $values['DeploymentDirectory'] = if ($null -ne $request.deploymentDirectory) { [string]$request.deploymentDirectory } else { '' }
    }
    $rules = @{}
    $original = @{}
    foreach ($key in $values.Keys) {
        $rules[$key] = if ($key -eq 'DebuggerFlavor') { $general } else { $remote }
        # 保留宏原文，避免回滚时把 TargetName 固化为当前文件名。
        $original[$key] = $rules[$key].GetUnevaluatedPropertyValue($key)
    }
    $changed = @()
    try {
        foreach ($key in $values.Keys) {
            if ($original[$key] -ceq $values[$key]) { continue }
            $changed = @($key) + $changed
            $rules[$key].SetPropertyValue($key, $values[$key])
        }
        if ($changed.Count) {
            $project.Save('')
            if (!$project.Saved) { throw 'VS 未确认项目已保存。' }
        }
        foreach ($key in $values.Keys) {
            if ($rules[$key].GetUnevaluatedPropertyValue($key) -cne $values[$key]) {
                throw "属性回读不一致：$key"
            }
        }
    } catch {
        $reason = $_.Exception.Message
        $failed = @()
        foreach ($key in $changed) {
            try {
                if ([string]::IsNullOrEmpty($original[$key])) {
                    $rules[$key].DeleteProperty($key)
                } else {
                    $rules[$key].SetPropertyValue($key, $original[$key])
                }
            } catch { $failed += $key }
        }
        if ($changed.Count) {
            try { $project.Save('') } catch { $failed += '保存' }
        }
        if ($failed.Count) { throw "$reason 回滚失败，请检查 VS 属性：$failed" }
        throw "$reason 已尝试恢复原设置，请核对 VS 属性。"
    }
}

try {
    $line = if ($args.Count) { $args[0] } else { [Console]::ReadLine() }
    $request = [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($line)) | ConvertFrom-Json
    # 按 ROT 名称（含进程号）定位实例，避免 GetActiveObject 选错窗口。
    if (!('VsRot' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.ComTypes;
using System.Collections.Generic;
public static class VsRot {
    [DllImport("ole32.dll", PreserveSig=false)]
    static extern void CreateBindCtx(uint reserved, out IBindCtx context);
    public static Dictionary<string,object> Find(string target) {
        IBindCtx context;
        CreateBindCtx(0, out context);
        IRunningObjectTable table;
        context.GetRunningObjectTable(out table);
        IEnumMoniker cursor;
        table.EnumRunning(out cursor);
        var entry = new IMoniker[1];
        var result = new Dictionary<string,object>();
        while (cursor.Next(1, entry, IntPtr.Zero) == 0) {
            try {
                string name;
                entry[0].GetDisplayName(context, null, out name);
                if (!name.StartsWith("!VisualStudio.DTE.") || (target.Length > 0 && target != name)) continue;
                object instance;
                if (table.GetObject(entry[0], out instance) == 0 && instance != null)
                    result[name] = instance;
            } catch (COMException) {} catch (UnauthorizedAccessException) {}
        }
        return result;
    }
}
'@
    }
    $instances = [VsRot]::Find([string]$request.instance)
    $results = @()
    $issues = @()
    $applied = $false
    foreach ($instance in $instances.Keys) {
        try {
            $dte = $instances[$instance]
            $solution = $dte.Solution
            if (!$solution.IsOpen -or !$solution.FullName) { continue }
            if ($request.instance -and $solution.FullName -ne $request.solution) { continue }
            if ($request.action -eq 'discover') {
                $projects = @()
                $p = Get-StartupProject $solution
                if ($p) { $projects = @(Get-VsOptions $p @($p.UniqueName)) }
                $results += @{ instance = $instance; solution = $solution.FullName; projects = $projects }
                continue
            }
            if ($request.instance -and $request.action -in @('list','attach')) {
                $response = Invoke-RemoteDebug $dte $request
                [Console]::WriteLine((ConvertTo-Json -InputObject $response -Depth 6 -Compress))
                return
            }
            $startup = @($solution.SolutionBuild.StartupProjects)
            $projects = @()
            foreach ($project in (Get-VsProjects $solution.Projects)) {
                if ($request.instance) {
                    if ($project.FullName -eq $request.path -and $project.UniqueName -eq $request.id) {
                        Set-VsDebug $dte $project $request
                        $applied = $true
                        break
                    }
                } else {
                    try { $projects += Get-VsOptions $project $startup }
                    catch { $issues += "$($project.Name) 无法读取配置" }
                }
            }
            if ($projects.Count) {
                $results += @{ instance = $instance; solution = $solution.FullName; projects = $projects }
            }
        } catch {
            if ($request.instance) { throw }
            $issues += "$instance 无法读取，请检查 VS 是否忙碌或权限不同"
        }
    }
    if ($request.instance -and !$applied) { throw '未找到原 VS 实例或项目，请刷新后重试。' }
    $response = @{ solutions = $results; issues = ($issues -join '，'); applied = $applied }
} catch {
    $response = @{ error = $_.Exception.Message }
}
[Console]::WriteLine((ConvertTo-Json -InputObject $response -Depth 10 -Compress))
