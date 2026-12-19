# 开发与发布编码约束

本文件适用于整个仓库，所有开发者及 AI 在其他电脑上继续开发时也必须遵循。
修改界面文案、更新说明或执行发布前，先阅读《发布操作说明.md》的“编码与中文完整性”一节。

- 修改代码前先讨论完整方案及 Potential Risks；仅在用户回复准确口令 `confirm` 后实施。
- 所有新增文本文件使用 UTF-8；修改现有文件保留原编码、BOM 和换行方式，禁止依赖系统默认代码页。
- Visual Studio 的 Debug、Release 必须显式指定 `/utf-8`；CMake、qmake 保持同等约束，不得通过升级 Qt 或其他依赖解决编码问题。
- 中文 HTML 等长文本优先存为 UTF-8 资源并显式解码，不依赖 C++ 原始字符串的编译器编码行为。
- PowerShell 读写中文文本必须显式指定 UTF-8；传给 GitHub CLI 的正文先写入 UTF-8 文件，再使用 `--notes-file` 等文件参数。
- 对修改范围内的中文逐项核对语义、标点、HTML 标签及换行。能够解析 UTF-8 或 JSON 不等于没有乱码。
- 出现替换字符、异常私用区字符、可疑汉字串、残缺标签或字面量转义换行时，查明来源并修复；禁止将乱码替换为问号后继续发布。
- 发布前核对示例弹窗、程序更新说明及生成的 Release 正文；上传后回读 GitHub 正文并与本地 UTF-8 文件比较。发现乱码不得发布，已发布正文需修复并再次回读。
- 发布说明只能记录实际执行的验证；未运行的检查必须标为未验证，不得沿用历史版本的通过结论。
- 默认仅对修改文件做必要基础静态检查、差异、编码/BOM、换行及空白检查；未经用户在当前任务明确要求，不运行编译、构建或全项目扫描。
- 保留用户已有修改及函数头注释，不擅自升级/降级依赖或调整目录结构。

## 版本号、更新说明与新功能指引

- 每次新增或调整用户可见功能、修复用户可感知的问题时，必须在同一变更中核对目标版本并更新说明。已发布的版本不得复用；未指定版本时，在方案中提出下一补丁版本，确认后实施。同一待发布版本内的多项变更合并记录，保留已有条目。
- 同步更新 `src/main.cpp` 的应用版本、`CMakeLists.txt` 的项目版本、`update.json` 的 `version` 和 `tests/sync_tests.cpp` 中 `initTestCase` 的应用版本，四处必须一致。
- 在 `update.json` 中同步维护 `notes` 摘要和 `sections` 分类明细，写清用户能做什么、从哪里进入及必要限制。核对 `releaseUrl`、`patchUrl`、`installerUrl` 与发布方式、标签及附件名，发布前确认实际提供的附件和校验文件，禁止指向不存在的更新包。
- 新增功能或主要操作流程变化时，必须同步更新 `resources/feature-guide.html`，将本版重点、操作步骤和注意事项置于近期功能回顾之前，保留 `{{APP_VERSION}}`。为本轮新指引递增一次 `src/appconfig.h` 中的 `AppConfig::kCurrentFeatureGuideVersion`，同步调整指引内容和升级后仅展示一次的回归用例。仅修正错字或普通缺陷时无需重复弹出指引。
- 交付前逐项说明版本、更新说明、指引及验证情况；不适用的项目注明原因。版本更新不代表已获准构建、打包或发布。

## 界面外观与圆角规范

- 所有应用窗口、子对话框、消息框和输入弹窗必须使用 `RoundedMainWindow`、`RoundedDialog`、`RoundedMessageBox` 或 `RoundedInputDialog`；禁止直接实例化裸 `QDialog`、调用 `QMessageBox::*` 或 `QInputDialog::*`（`QFileDialog` 等系统原生选择器除外）。
- 控件视觉样式统一收口于 `resources/interface.qss`；新增或引入新控件类（如 `QTreeView`/`QTreeWidget`、`QComboBox`、`QSpinBox` 等）时，必须同步检查并补齐 `border`、`border-radius`、悬停/聚焦/禁用态及表头首尾顶角圆角，禁止通过局部 `setStyleSheet` 破坏既有圆角。
- `QMenu` 与 `QComboBox` 下拉弹层的圆角必须统一通过 `Appearance` 全局弹层事件过滤器启用 `Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint` 与 `Qt::WA_TranslucentBackground` 并关闭菜单/下拉系统动画后，再由 `resources/interface.qss` 绘制圆角；禁止仅在 QSS 中裸加 `border-radius`、禁止在可见状态下修改 `windowFlags`、禁止使用 `setMask()` 或直接给弹层挂载 `QGraphicsDropShadowEffect`。

## Windows 无终端黑框规范

- `CMakeLists.txt`（`WIN32`）、`RemoteReleaseSync.vcxproj`（`<SubSystem>Windows</SubSystem>`）与 `RemoteReleaseSync.pro`（不启用 `console`）必须始终保持 Windows GUI 子系统，禁止改为控制台子系统导致启动时弹出黑色终端窗口。
- Windows 下所有后台命令行 `QProcess` / `CreateProcessW`（含 `powershell.exe`、`robocopy`、`FastCopy`、`rclone`、`vswhere` 等，显式拉起的 GUI 程序如 `explorer.exe` 除外）必须显式设置 `CREATE_NO_WINDOW`，不得仅依赖 `-WindowStyle Hidden`。

## 同步速率优先与性能基线规范

- **同步吞吐优先于次要交互**：高速稳定同步是本工具第一核心目标。禁止为了迁就同步期间手动打开共享浏览等低频次要场景，而对 `robocopy` / `FastCopy` / `rclone` 做过度限流（例如禁止将百兆单通道硬压至 `/MT:2` 或单线程）。
- **已验证实测性能基线（2026-12-20，v1.1.27 后重构基线）**：
  - 测试环境：本机千兆物理网卡（`1 Gbps`，排除代理 TUN 对 `192.168.0.0/16` 的拦截）→ 远端百兆机台（`100 Mbps`，SMB 理论有效上限约 `11.2 ~ 11.4 MiB/s`），同步典型 `Release` 目录（109 个 `.dll/.exe/.pdb`，共 `1,449.9 MiB`）。
  - 当前水准：拷贝前扫描 + 连共享 `0.002 秒`，纯 `robocopy`（`/MT:8` + 体积降序）耗时 `134.12 秒`（均速 `10.81 MiB/s`，`10% → 100%` 持续 `11.0 ~ 11.7 MiB/s`），拷贝后复扫 `0.18 秒`，端到端总耗时 `134.32 秒`（`10.79 MiB/s`，超过 `v1.1.27` 同条件实测 `134.64 秒 / 10.72 MiB/s`）。
  - 5 轮 1 GiB 自动化实机压测基线（`tools/run-live-copy-benchmark.ps1` + `.gitignore` 的 `tests/fixtures/benchmark-1g.zip`，82 个真实 `.dll/.pdb` 共 `1,031.5 MiB` → `ReleaseTest`）：连续 5 轮均通过零漏拷复扫，`avg = 10.83 MiB/s`（`min = 10.62`、`max = 10.92 MiB/s`），拷贝后复扫最大耗时 `7 ms`。
  - 后续任何涉及扫描、连接复用、并发度、批次排序或拷贝引擎参数的改动，不得造成上述扫描耗时（`< 1 秒`）或百兆/千兆有效吞吐显著退化（退化超过 5% 必须查明原因或回退）。
- **已踩坑的硬性禁区（禁止回退）**：
  - **禁止对 SMB / UNC 网络路径启用 `robocopy /J`（无缓冲 I/O）**：Windows SMB 下 `/J` 会绕过客户端异步写回缓存，实测会导致中大型 `.pdb` 同步速度从 `10+ MiB/s` 暴跌至 `2.8 MiB/s`（降速 3~4 倍）；`/J` 仅允许用于本机固定磁盘间超超大文件（平均 `>= 512 MiB`）。
  - **保持同目录批次按文件体积降序排列（LPT 调度）**：确保大体积 `.pdb` 最先并行起跑，避免尾段单线程拖尾及大文件关闭刷盘期间网口掉零。
  - **保持共享连接复用与原生目录扫描**：禁止在每轮同步前重复断开/重建已复用 SMB 会话，禁止在纯同步启动阶段夹带无关的 Dump 全盘扫描拖慢起步。
  - **网络速率与网卡监控必须过滤代理虚拟 TUN 网卡**（`Meta`/`Mihomo`/`Clash`/`Wintun`/`WireGuard` 等），避免错误将虚拟 100 Gbps 网卡当成真实 SMB 发送网卡。
