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

## 界面外观与圆角规范

- 所有应用窗口、子对话框、消息框和输入弹窗必须使用 `RoundedMainWindow`、`RoundedDialog`、`RoundedMessageBox` 或 `RoundedInputDialog`；禁止直接实例化裸 `QDialog`、调用 `QMessageBox::*` 或 `QInputDialog::*`（`QFileDialog` 等系统原生选择器除外）。
- 控件视觉样式统一收口于 `resources/interface.qss`；新增或引入新控件类（如 `QTreeView`/`QTreeWidget`、`QComboBox`、`QSpinBox` 等）时，必须同步检查并补齐 `border`、`border-radius`、悬停/聚焦/禁用态及表头首尾顶角圆角，禁止通过局部 `setStyleSheet` 破坏既有圆角。
- `QMenu` 与 `QComboBox` 下拉弹层的圆角必须统一通过 `Appearance` 全局弹层事件过滤器启用 `Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint` 与 `Qt::WA_TranslucentBackground` 并关闭菜单/下拉系统动画后，再由 `resources/interface.qss` 绘制圆角；禁止仅在 QSS 中裸加 `border-radius`、禁止在可见状态下修改 `windowFlags`、禁止使用 `setMask()` 或直接给弹层挂载 `QGraphicsDropShadowEffect`。

## Windows 无终端黑框规范

- `CMakeLists.txt`（`WIN32`）、`RemoteReleaseSync.vcxproj`（`<SubSystem>Windows</SubSystem>`）与 `RemoteReleaseSync.pro`（不启用 `console`）必须始终保持 Windows GUI 子系统，禁止改为控制台子系统导致启动时弹出黑色终端窗口。
- Windows 下所有后台命令行 `QProcess` / `CreateProcessW`（含 `powershell.exe`、`robocopy`、`FastCopy`、`rclone`、`vswhere` 等，显式拉起的 GUI 程序如 `explorer.exe` 除外）必须显式设置 `CREATE_NO_WINDOW`，不得仅依赖 `-WindowStyle Hidden`。
