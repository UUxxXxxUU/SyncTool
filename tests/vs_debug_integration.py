"""Run on Windows with VS2022 and a built SyncToolTests.exe."""
import base64
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import uuid
import xml.etree.ElementTree as ET


ROOT = Path(__file__).resolve().parents[1]
PS = Path(os.environ["SystemRoot"]) / "System32/WindowsPowerShell/v1.0/powershell.exe"
SCRIPT = (ROOT / "resources/vs-debug.ps1").read_text(encoding="utf-8-sig")
CONFIGS = ["Release|x64", "Debug|x64", "Debug|Win32"]
EXPECTED = {
    "RemoteDebuggerCommand": r"\\qa-host\共享 目录\Release\$(TargetName).exe",
    "RemoteDebuggerWorkingDirectory": r"\\qa-host\共享 目录\Release",
    "RemoteDebuggerServerName": "qa-host",
    "RemoteDebuggerConnection": "RemoteWithoutAuthentication",
    "DebuggerFlavor": "WindowsRemoteDebugger",
}


def make_solution(folder, name):
    folder.mkdir()
    guid = "{" + str(uuid.uuid4()).upper() + "}"
    lines = ["Microsoft Visual Studio Solution File, Format Version 12.00",
             "# Visual Studio Version 17",
             f'Project("{{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}}") = "{name}", "{name}.vcxproj", "{guid}"',
             "EndProject", "Global", "\tGlobalSection(SolutionConfigurationPlatforms) = preSolution"]
    lines.extend(f"\t\t{c} = {c}" for c in CONFIGS)
    lines.extend(["\tEndGlobalSection", "\tGlobalSection(ProjectConfigurationPlatforms) = postSolution"])
    for c in CONFIGS:
        lines.extend(f"\t\t{guid}.{c}.{key} = {c}" for key in ("ActiveCfg", "Build.0"))
    lines.extend(["\tEndGlobalSection", "EndGlobal", ""])
    solution = folder / (name + ".sln")
    solution.write_text("\n".join(lines), encoding="utf-8-sig")
    entries = ""
    for c in CONFIGS:
        cfg, arch = c.split("|")
        entries += f'<ProjectConfiguration Include="{c}"><Configuration>{cfg}</Configuration><Platform>{arch}</Platform></ProjectConfiguration>'
    solution.with_suffix(".vcxproj").write_text(f"""<Project DefaultTargets="Build" xmlns="http://schemas.microsoft.com/developer/msbuild/2003">
    <ItemGroup Label="ProjectConfigurations">{entries}</ItemGroup>
    <PropertyGroup Label="Globals"><ProjectGuid>{guid}</ProjectGuid><WindowsTargetPlatformVersion>10.0</WindowsTargetPlatformVersion></PropertyGroup>
    <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.Default.props" />
    <PropertyGroup Label="Configuration"><ConfigurationType>Application</ConfigurationType><PlatformToolset>v143</PlatformToolset></PropertyGroup>
    <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.props" />
    <PropertyGroup><OutDir>$(ProjectDir)$(Configuration)\\</OutDir></PropertyGroup>
    <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.targets" />
</Project>""", encoding="utf-8")
    return solution


def invoke(script, request):
    args = [PS, "-NoProfile", "-NonInteractive", "-STA", "-EncodedCommand",
            base64.b64encode(script.encode("utf-16le")).decode()]
    result = subprocess.run(args, input=base64.b64encode(json.dumps(request).encode()) + b"\n",
                            capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW, timeout=45)
    if not result.stdout:
        raise RuntimeError(result.stderr.decode(errors="replace")[:800])
    return json.loads(result.stdout)


def wait_for(process, solution):
    instance = f"!VisualStudio.DTE.17.0:{process.pid}"
    # Limit discovery to the new process even if other IDEs are open.
    script = SCRIPT.replace("[VsRot]::Find([string]$request.instance)", f"[VsRot]::Find('{instance}')")
    deadline = time.monotonic() + 100
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError("Test IDE exited prematurely")
        result = invoke(script, {})
        if "error" in result:
            raise RuntimeError(result["error"])
        for item in result["solutions"]:
            if item["instance"] == instance and Path(item["solution"]) == solution:
                project = item["projects"][0]
                if Path(project["path"]) != solution.with_suffix(".vcxproj"):
                    raise RuntimeError("Unexpected startup project")
                print(instance, project, flush=True)
                return item, project
        print("Waiting", instance, result.get("issues"), flush=True)
        time.sleep(3)
    raise TimeoutError(str(solution))


def close(process):
    if process.poll() is None:
        print("Closing test IDE", process.pid, flush=True)
        script = SCRIPT.split("    $instances =")[0] + """
    $ide = [VsRot]::Find($request.instance)[$request.instance]
    if (!$ide -or $ide.Solution.FullName -ne $request.solution) { throw 'Unexpected solution' }
    $ide.Solution.Close($false)
    $ide.Quit()
    $response = @{ closed = $true }
} catch { $response = @{ error = $_.Exception.Message } }
[Console]::WriteLine((ConvertTo-Json -InputObject $response -Compress))
"""
        result = invoke(script, dict(instance=f"!VisualStudio.DTE.17.0:{process.pid}",
                                     solution=str(process.args[1])))
        print(result, flush=True)
        process.wait(timeout=30)


def check_disk(solution, expected):
    user = solution.with_suffix(".vcxproj.user")
    actual = {}
    if user.exists():
        for group in ET.parse(user).getroot():
            for field in group:
                key = field.tag.split("}")[-1]
                if key in EXPECTED:
                    assert "Release|x64" in group.get("Condition", ""), group.attrib
                    actual[key] = field.text
    assert actual == expected, actual


def main():
    ide, tests = (Path(arg).resolve(strict=True) for arg in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix="VS QA ") as temp:
        a, b = [make_solution(Path(temp) / name, name) for name in ("AppA", "AppB")]
        processes = []
        try:
            for solution in (a, b):
                processes.append(subprocess.Popen([ide, solution]))
            item, project = wait_for(processes[0], a)
            wait_for(processes[1], b)
            assert project["startup"] and set(CONFIGS) == {o["name"] for o in project["options"]}
            request = dict(instance=item["instance"], solution=str(b), path=project["path"],
                           id=project["id"], config=CONFIGS[0])
            assert "error" in invoke(SCRIPT, request)
            check_disk(a, {})
            env = dict(os.environ, VS_QA_SOLUTION=str(a), VS_QA_INSTANCE=item["instance"],
                       VS_QA_SECOND=str(b), QT_QPA_PLATFORM="windows")
            log = Path(temp) / "ui.txt"
            try:
                subprocess.run([tests, "vsDebugLive", "-o", f"{log},txt"], env=env, check=True, timeout=100)
            finally:
                if log.exists():
                    print(log.read_text(encoding="mbcs", errors="replace"), flush=True)
            close(processes[0])
            check_disk(a, EXPECTED)
            check_disk(b, {})
            request.update(solution=str(a), command=r"\\qa-host\other\$(TargetName).exe",
                           directory=r"\\qa-host\other", server="qa-host", connection="RemoteWithAuthentication")
            assert "error" in invoke(SCRIPT, request), "Closed instance was accepted"
            processes.append(subprocess.Popen([ide, a]))
            reopened, _ = wait_for(processes[-1], a)
            request.update(instance=reopened["instance"])
            # Inject a single failure after the first real property write, in memory only.
            setter = "$rules[$key].SetPropertyValue($key, $values[$key])"
            assert SCRIPT.count(setter) == 1
            failed = invoke(SCRIPT.replace(setter, setter + "; throw 'QA rollback'"), request)
            assert "QA rollback" in failed.get("error", ""), failed
            close(processes[-1])
            check_disk(a, EXPECTED)
            check_disk(b, {})
            print("PASS: stale target, UI write, configuration and instance isolation, persistence, rollback")
        finally:
            for process in processes:
                close(process)


if __name__ == "__main__":
    main()
