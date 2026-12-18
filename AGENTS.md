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
