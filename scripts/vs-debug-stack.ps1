#Requires -Version 5.1
# Read VS debugger stack via ROT (VisualStudio.DTE.*). Run: powershell.exe -sta -File scripts\vs-debug-stack.ps1
param(
    [string[]]$ProgIds = @(
        'VisualStudio.DTE.18.0',
        'VisualStudio.DTE.17.0',
        'VisualStudio.DTE.16.0'
    )
)

$ErrorActionPreference = 'Stop'

function Get-DteInstance {
    param([string[]]$Ids)
    foreach ($id in $Ids) {
        try {
            $dte = [Runtime.InteropServices.Marshal]::GetActiveObject($id)
            if ($null -ne $dte) {
                return @{ ProgId = $id; Dte = $dte }
            }
        } catch {
            # try next ProgId
        }
    }
    return $null
}

$found = Get-DteInstance -Ids $ProgIds
if ($null -eq $found) {
    Write-Output 'NO_DTE: No running Visual Studio instance found in ROT.'
    exit 2
}

$dte = $found.Dte
Write-Output ("DTE: {0}" -f $found.ProgId)
Write-Output ("Solution: {0}" -f $dte.Solution.FullName)
Write-Output ("Mode: {0}" -f $dte.Debugger.CurrentMode)

$dbg = $dte.Debugger
if ($dbg.CurrentMode -eq 0) {
    Write-Output 'Debugger is in Design mode (not debugging).'
    exit 3
}

$thread = $dbg.CurrentThread
Write-Output ("Thread: {0}" -f $thread.Name)
$frames = $thread.StackFrames
$count = $frames.Count
Write-Output ("StackFrames: {0}" -f $count)

for ($i = 1; $i -le $count; $i++) {
    $frame = $frames.Item($i)
    $name = $frame.FunctionName
    $module = ''
    try { $module = $frame.Module } catch { }
    Write-Output ("  [{0}] {1}  ({2})" -f $i, $name, $module)
}

exit 0