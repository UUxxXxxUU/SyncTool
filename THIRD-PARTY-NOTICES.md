# 第三方组件与许可证

SyncTool 主程序使用木兰宽松许可证第 2 版，见 [LICENSE](LICENSE)。

| 组件 | 用途与分发方式 | 许可与源码 |
| --- | --- | --- |
| Qt 5.12.3 MSVC x64 | Windows 界面及网络访问，动态链接。发行包中的 Qt DLL 可以替换为兼容的修改版本。Qt SVG 使用 XSVG，图像插件包含 libtiff 4.0.10 和 libwebp 1.0.2，相关许可和 WebP 专利许可随包提供。 | 发行包的 `LICENSES` 提供 Qt 及组件许可，见 [对应源码](https://download.qt.io/archive/qt/5.12/5.12.3/single/) 和 [Qt 的 LGPL 说明](https://www.qt.io/licensing/open-source-lgpl-obligations)。 |
| OpenSSL 1.0.2u x64 | 本次发行选用的 Qt HTTPS 运行库。 | 许可、构建信息及二进制摘要随包提供。见 [对应源码](https://github.com/openssl/openssl/tree/OpenSSL_1_0_2u) 和 [二进制来源](https://github.com/IndySockets/OpenSSL-Binaries/blob/master/openssl-1.0.2u-x64_86-win64.zip)。包含 OpenSSL Project、Eric Young 及 Tim Hudson 开发的软件。 |
| FastCopy 3.63 | 可选复制引擎，作为可独立运行的 Win32 程序通过原有命令行调用。发行包内的程序为 `FastCopy.exe`。 | [GPLv3](https://github.com/shirouzu/FastCopy/blob/72655443c775af09a69cc2fd2aa6a602b4d987c9/doc/license-gpl3.txt)。发行包的 `FastCopy` 目录含上游许可、xxHash 许可及对应源码 `FastCopy-3.63-source.zip`。 |
| xxHash 0.6.5 | FastCopy 3.63 随源码提供并静态编译的哈希实现。 | [BSD 2-Clause](https://github.com/shirouzu/FastCopy/blob/72655443c775af09a69cc2fd2aa6a602b4d987c9/external/xxhash/LICENSE)。 |
| Crashpad | 独立崩溃报告组件，包含 mini_chromium、zlib 及 getopt。 | [Crashpad 源码及依赖](https://github.com/getsentry/crashpad/tree/e24b0f9e760e27464fe2ed30fdd7be45a27a67ad)。Crashpad 和 mini_chromium 采用 BSD 3-Clause，zlib 采用 zlib 许可。getopt 由 Gregory Pietsch 贡献并放入公有领域。 |
| spdlog 1.15.3 与 fmt 11.2.0 | 日志及格式化。 | 见 [spdlog 许可](third_party/spdlog/LICENSE) 和 [fmt 许可](third_party/spdlog/include/spdlog/fmt/bundled/fmt.license.rst)，均随包提供。 |
| Qt-FramelessWindow | 无边框窗口。 | [MIT](third_party/qt-frameless-window/LICENSE)。[上游固定提交](https://github.com/winsoft666/Qt-FramelessWindow/tree/326a15011a87d776a4a40f4bb395b62b15dd1e22)及本地调整见 [组件说明](third_party/qt-frameless-window/README.md)。 |
| rclone | 用户自行放入程序目录或加入 PATH 的可选复制引擎。 | [MIT](https://github.com/rclone/rclone/blob/master/COPYING)。 |

Microsoft Visual C++ v142 运行库依据 Microsoft 的再分发许可提供。

## 重建 FastCopy

发行包中 FastCopy 3.63 的源码固定为 [72655443c775af09a69cc2fd2aa6a602b4d987c9](https://github.com/shirouzu/FastCopy/tree/72655443c775af09a69cc2fd2aa6a602b4d987c9)。解开 `FastCopy-3.63-source.zip`，在源码根目录使用 Visual Studio 2022 的 MSBuild 和 v142 工具集执行：

```text
MSBuild.exe FastCopy.sln /t:FastCopy /p:Configuration=Release /p:Platform=x64 /p:PlatformToolset=v142 /p:WindowsTargetPlatformVersion=10.0.26100.0
```

生成的 `x64\Release\FastCopy.exe` 可放到 SyncTool 发行包的 `FastCopy` 目录中。仓库的 [构建脚本](tools/build-fastcopy.ps1) 使用同一组编译选项。
