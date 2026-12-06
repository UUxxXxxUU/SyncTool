# 自定义复制组件接入指南

SyncTool 的「按类型复制」通过 FastCopy 兼容命令行调用程序目录下的 `CustomCopy\test.exe`。单独部署的 FastCopy 成品和按本文接入的自定义组件使用同一个入口。发行包保留普通复制引擎 `FastCopy\FastCopy.exe`，`test.exe` 走独立的部署流程。

本目录是面向 Windows 的 C++17 源码模板。`main.cpp` 负责命令行解析、文件清单、日志和退出码，开发者在 `copy_and_verify.cpp` 中实现自己的读写、校验和时间戳处理。模板的占位函数会返回失败，便于先验证错误处理。

## 开发与部署

1. 复制本目录作为独立工程。准备 Visual Studio 2022 的 C++ 桌面开发工具及 CMake，也可以用其他语言实现相同的接口。
2. 实现 `copyAndVerify(source, destination)`。两个参数都是绝对路径，`destination` 已由框架拼成临时目录下的原文件名。直接在本进程读取源文件、覆盖临时目标并关闭写入句柄。
3. 使用同一读取语义对源数据和写入后的目标内容做校验，例如分别计算 SHA-256。写入和校验完成后保留源文件的最后修改时间。完成上述操作后函数正常返回。任一环节失败时抛出带 UTF-8 错误描述的异常。
4. 构建 x64 版本，先用下文的临时样本验证成功和失败路径。完成组件评审后，将成品单独部署到 `RemoteReleaseSync.exe` 同目录下的 `CustomCopy\test.exe`。
5. 在「偏好设置 → 按类型复制」填写扩展名，例如 `dll; pdb`，再用隔离的目标共享进行接入测试。

在模板目录中运行以下命令可独立构建，产物位于 `$build\Release\test.exe`。

```powershell
$build = Join-Path $env:LOCALAPPDATA 'SyncTool\copy-template-build'
cmake -S . -B $build -G 'Visual Studio 17 2022' -A x64
cmake --build $build --config Release
```

## 命令行参数

SyncTool 按目录分批启动进程，使用一个参数传递一个完整路径。Windows 参数解析必须保留路径中的空格和中文。应用传入的目标目录通常带有末尾反斜杠。

| 参数 | 模板行为与接入约定 |
| --- | --- |
| `/srcfile_w=<清单>` | 必填。绝对路径。清单为 UTF-16LE，带 `FF FE` BOM，每行一个绝对源文件路径，以 CRLF 结束。路径按原样读取，包含空格时也无需在清单行外加引号。 |
| `/to=<目录>` | 必填。已存在的目标暂存目录。组件将本批源文件按原文件名写入此目录。 |
| `/cmd=force_copy` | 必填。当临时目标已存在时覆盖它。SyncTool 决定哪些文件需要复制及何时替换正式目标。 |
| `/verify=TRUE` | 必填。每个文件的内容校验成功后才可报告该文件完成。 |
| `/logfile=<日志>` | 必填。绝对路径。模板追加 UTF-8 日志，详细错误也写入标准错误。 |
| `/no_ui`、`/force_close` | 无交互运行。进程结束代表本批操作已完成，不弹窗等待确认。 |
| `/bufsize=64`、`/force_start=2`、`/speed=full` | FastCopy 的缓冲、启动和速度选项。模板接受这些参数，实际缓冲策略由自定义实现决定。不同任务可以同时启动。 |
| `/acl=FALSE`、`/stream=FALSE` | 处理普通文件内容，访问控制表和备用数据流由原有系统行为决定。 |
| `/linkdest=FALSE`、`/recreate=FALSE`、`/postproc=FALSE` | 使用普通临时文件，完成后直接返回。模板接受这些兼容选项。 |
| `/log`、`/utf8`、`/filelog=FALSE` | 启用 UTF-8 诊断日志。模板不另建文件清单日志。 |

本批所有文件均已复制、关闭并校验成功时返回 `0`。参数无效、清单错误、读写失败或校验不一致时返回非零。SyncTool 据此决定是否用暂存文件替换正式目标。取消同步时，SyncTool 可能直接结束进程并清理暂存文件，因此写入及校验都要在当前调用内完成。实现须将读写限制在清单与暂存目录所指定的范围内。

## 独立验证

下面的 PowerShell 示例只写入一个独立的临时目录，准备含中文和空格的文件名及 UTF-16LE 清单。原样构建的模板预期在 `copyAndVerify` 处返回非零。实现复制函数后，预期退出码为 `0`，两份文件的 SHA-256 相同。

```powershell
$work = Join-Path ([IO.Path]::GetTempPath()) ('SyncTool-copy-qa-' + [Guid]::NewGuid().ToString('N'))
$inputDir = Join-Path $work '输入 文件'
$stage = Join-Path $work '暂存 文件'
$null = New-Item -ItemType Directory -Path $inputDir, $stage
$source = Join-Path $inputDir '中文 文件.dll'
$manifest = Join-Path $work 'source-list.txt'
$log = Join-Path $work 'copy.log'
[IO.File]::WriteAllText($source, 'SyncTool validation sample', [Text.UTF8Encoding]::new($false))
[IO.File]::WriteAllText($manifest, $source + "`r`n", [Text.UnicodeEncoding]::new($false, $true))

$exe = Join-Path $build 'Release\test.exe'
$copyArgs = @(
    '/no_ui', '/force_close', '/cmd=force_copy', '/bufsize=64', '/force_start=2',
    '/speed=full', '/verify=TRUE', '/acl=FALSE', '/stream=FALSE', '/linkdest=FALSE',
    '/recreate=FALSE', '/postproc=FALSE', '/log', '/utf8', '/filelog=FALSE',
    "/logfile=$log", "/srcfile_w=$manifest", "/to=$stage"
)
& $exe @copyArgs
$result = $LASTEXITCODE
Get-Content -LiteralPath $log -Encoding utf8
if ($result -eq 0) {
    $copied = Join-Path $stage (Split-Path -Leaf $source)
    if ((Get-FileHash -LiteralPath $source).Hash -ne (Get-FileHash -LiteralPath $copied).Hash) {
        throw 'The copied file does not match the source.'
    }
}
"Exit code: $result"
```

接入 SyncTool 后再检查以下场景：

- 同批包含命中和未命中的文件类型，日志应分别显示 `test.exe` 和原复制引擎。
- 目标已存在旧文件，校验成功后才替换。模拟读写或校验失败时应保留正式目标，日志应给出错误。
- 取消并重新同步，未完成的文件应能重试。成功后再次同步，文件状态相同的条目应跳过。
- 在实际使用的共享权限下测试 UNC 路径、中文、空格和同目录多个文件。
