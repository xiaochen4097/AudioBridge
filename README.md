# AudioBridge — Adobe Premiere Pro / After Effects 原生多格式音频导入插件

[![License: MITNC-1.0](https://img.shields.io/badge/License-MITNC--1.0-red.svg)](https://github.com/the-shop/mitnc/blob/main/LICENSE)

**AudioBridge** 是一款基于 **Adobe MediaCore C++ Importer SDK (`.prm`)** 与 **FFmpeg (LGPL)** 构建的 Windows x64 原生音频导入插件。安装到 Adobe 共享 MediaCore 插件目录后，**Adobe Premiere Pro**、**Adobe After Effects** 与 **Adobe Media Encoder** 均可直接拖拽或 `Ctrl+I` 原生导入原本不支持的音频格式，**无需生成中间 WAV 转码文件**。

---

## 支持的音频格式

| 类别 | 格式 | 扩展名 | 说明 |
| --- | --- | --- | --- |
| 无损格式 | FLAC | `.flac` | 支持 16/24-bit、44.1kHz~192kHz+、单/立体/5.1/7.1、内嵌 CUESHEET |
| 无损格式 | WavPack | `.wv` | 支持 16/24/32-bit int 与 32-bit float、多声道 |
| 无损格式 | Monkey's Audio | `.ape` | 支持 APEv2 标签与内嵌 CUE |
| 无损格式 | True Audio | `.tta` | 支持 TTA 无损音频 |
| 无损格式 | TAK | `.tak` | 支持 Tom's Lossless Audio Kompressor |
| 开源/网络 | Ogg Audio | `.ogg`, `.oga` | 自动识别容器内的 Vorbis / Opus / FLAC 流 |
| 开源/网络 | Opus | `.opus` | 自动处理 pre-skip (`initial_padding`) 与 MDCT 预卷精确 Seek |
| 封装格式 | Matroska Audio | `.mka` | 支持章节 (Chapters) 与多编码音轨 |
| 封装格式 | WebM Audio | `.weba` | 支持 Opus / Vorbis 音轨 |

---

## 核心技术特性

- **无损高规格直通**：通过 `libswresample` 直接输出 32-bit float 非交错（planar）浮点音频给 Premiere/AE 音频引擎，完整保留 24-bit / 32-bit float / 96kHz / 192kHz 精度，自动过滤异常 `NaN/Inf` 采样，并对超出 EOF 的尾部请求安全补零。
- **多声道与声道布局映射**：实现 `imGetAudioChannelLayout`，支持单声道、立体声、2.1、四声道、5.1（严格对齐 Premiere Pro 27.0 `PrSDKAudioSuite.h` 标准的 `L/R/C/LFE/Ls/Rs` 顺序并标注对应 `PrAudioChannelLabel`）、7.1（含 `SideLeft/SideRight`）及最多 32 通道。
- **采样级精确 Seek 与连续流缓冲**：内置每通道 FIFO 缓冲，连续读取（`position < 0` 或相邻区间，如波形 `.pek` 生成和顺序播放）零重复 Seek；随机跳跃采用动态预卷窗口（>= 250ms）+ 帧级 PTS 裁剪，兼顾无损与 Opus/Vorbis 等 MDCT 编码。
- **元数据、章节与内嵌 CUESHEET**：
  - 读取 Vorbis Comment / FLAC / ID3v2 / APEv2 / Matroska 标签。
  - 读取容器章节（`AVFormatContext::chapters`）及内嵌 `CUESHEET` 标签（支持 `TRACK` / `TITLE` / `PERFORMER` / `INDEX 01 MM:SS:FF`）。
  - 通过 `imGetMetaData` (`'XMP '`) 实时生成标准 Adobe XMP 数据包（含 `dc:*`、`xmpDM:*` 及 `xmpDM:Tracks` 标记轨道），并在剪辑「属性」对话框（`imAnalysis`）展示完整解码与标签详情。
- **原生 UTF-16 路径与零冲突 DLL 隔离**：
  - 通过自定义 `AVIOContext` 直接桥接 Windows `CreateFileW` 句柄，完美支持中文/Unicode 长路径、多进程共享只读及 `imQuietFile` 焦点切换释放文件锁。
  - 使用 MSVC `/DELAYLOAD` 延迟加载，并将 FFmpeg LGPL DLL 隔离部署在 `MediaCore\AudioBridge\ffmpeg\` 下，绝不与 Premiere 自带库或 BRAW Studio / Influx 等其他插件发生 DLL 冲突。

---

## 目录结构

```text
├── CMakeLists.txt                # CMake 构建工程（自动检测 FFmpeg 与 Premiere SDK）
├── src/
│   ├── core/                     # 纯 C++20 + FFmpeg 核心层（零 Adobe SDK 依赖，可独立单测）
│   │   ├── FormatRegistry.*      # 格式表、FourCC、双空字符扩展名编码、UTF-16/UTF-8 转换
│   │   ├── WinHandleIO.*         # Windows HANDLE -> FFmpeg AVIOContext 桥接
│   │   ├── MetadataExtractor.*   # 标签、章节、CUESHEET 解析、Adobe XMP 生成与属性报告
│   │   └── AudioDecoder.*        # 线程安全解码器、多声道重排、采样级 Seek 与 FIFO 缓冲
│   └── plugin/                   # 原生 Adobe MediaCore Importer (.prm) 适配层
│       ├── DllLoader.*           # 延迟加载 <plugin_dir>\ffmpeg\*.dll 隔离加载器
│       ├── PremiereImporter.*    # xImportEntry 与全部 MediaCore 选择器实现
│       ├── PremiereImporter.rc   # Windows IMPT 资源（必需）与版本信息
│       └── PremiereImporter.def  # 显式导出 xImportEntry
├── tests/
│   ├── AudioCoreTests.cpp        # 核心层单元与真实音频格式集成测试
│   └── PrmHostTests.cpp          # 模拟宿主加载 AudioBridge.prm 的端到端集成测试
└── scripts/
    ├── setup_ffmpeg.ps1          # 自动下载 FFmpeg LGPL Shared 开发包（支持系统代理）
    ├── build.ps1                 # 一键检测 VS/CMake/Ninja/SDK 并编译与测试
    ├── install.ps1               # 一键部署到 Adobe MediaCore 目录（自动请求 UAC）
    └── uninstall.ps1             # 一键卸载
```

---

## 快速开始：直接安装或从源码编译

> 如果不需要自行编译，可直接前往 [Releases](../../releases) 下载预编译的 Windows x64 安装包（`AudioBridge-v*-win64.zip`），解压后将 `AudioBridge` 文件夹复制到 `C:\Program Files\Adobe\Common\Plug-ins\7.0\MediaCore\` 并重启 Adobe 宿主软件即可。

### 1. 环境要求
- Windows 10/11 (x64)
- Visual Studio 2022 / Build Tools（含 MSVC x64 C++ 工具集与 CMake）
- **Adobe Premiere Pro C++ SDK**（免费官方下载，仅需 Adobe 账号）

### 2. 获取官方 Adobe Premiere Pro C++ SDK
> 因 Adobe 许可协议限制，官方 SDK 头文件不可随代码仓库分发，请按以下步骤从 Adobe 官网免费获取：

1. 打开 [Adobe Developer Console - Downloads](https://developer.adobe.com/console/downloads)（或 [Premiere Pro Developer 页面](https://developer.adobe.com/premiere-pro/)）。
2. 使用 **个人 Adobe ID** 登录（注意：企业/学校账号常会遇到 *Restricted Access* 提示，切换个人账号即可正常下载）。
3. 下载最新版 **Premiere Pro C++ SDK**（如 Premiere Pro 24/25/26/27 SDK，均兼容 MediaCore 7.0）。
4. 将下载的压缩包解压到本工程目录下的 `third_party\PremiereSDK\` 或保留官方目录名（如 `third_party\Premiere Pro 27.0 C++ SDK\`），构建脚本会自动匹配 `*Premiere*SDK*` 并递归查找 `PrSDKImport.h`（也可通过 `-PremiereSdkRoot` 参数或环境变量 `PREMIERE_SDK_ROOT` 指定路径）。

### 3. 一键下载 FFmpeg 依赖并编译
在 PowerShell 中执行：
```powershell
powershell -ExecutionPolicy Bypass -File scripts\build.ps1
```
- 如果尚未放置 Premiere SDK，该脚本仍会完整编译 `AudioCore` 核心库并运行 `AudioCoreTests.exe` 单元测试。
- 放置好 Premiere SDK 后重新运行上述命令，会自动生成并打包：
  ```text
  build\dist\AudioBridge\
  ├── AudioBridge.prm
  └── ffmpeg\
      ├── avutil-*.dll
      ├── swresample-*.dll
      ├── avcodec-*.dll
      └── avformat-*.dll
  ```

### 4. 一键安装到 Premiere Pro / After Effects / Media Encoder
请先关闭正在运行的 Premiere Pro、After Effects 和 Media Encoder，然后运行：
```powershell
powershell -ExecutionPolicy Bypass -File scripts\install.ps1
```
脚本会自动请求管理员权限，将插件安装至：
`C:\Program Files\Adobe\Common\Plug-ins\7.0\MediaCore\AudioBridge\`

重启 Premiere Pro 或 After Effects 后，即可直接将 `.flac` / `.opus` / `.ogg` / `.wv` / `.ape` / `.mka` 等文件拖入项目面板或通过「文件 -> 导入」导入。

### 5. 卸载
```powershell
powershell -ExecutionPolicy Bypass -File scripts\uninstall.ps1
```

---

## 常见问题排查

1. **PrPro / AE 启动后未识别 `.flac` 等格式？**
   - 检查 `C:\Program Files\Adobe\Common\Plug-ins\7.0\MediaCore\AudioBridge\AudioBridge.prm` 以及同目录下的 `ffmpeg\*.dll` 是否齐全。
   - 检查 Premiere 插件加载日志：`%APPDATA%\Adobe\Premiere Pro\<版本号>\Plugin Loading.log`，搜索 `AudioBridge` 查看具体加载状态。
   - 若 Premiere 缓存了旧插件列表，可按住 `Shift` 启动 Premiere Pro 以触发重新扫描插件。
2. **多声道（5.1 / 7.1）在时间轴中显示为单轨？**
   - Premiere Pro 的默认导入音轨映射由「编辑 -> 首选项 -> 时间轴 -> 默认音频轨道」控制；右键项目面板中的素材 ->「修改 -> 音频声道」可确认识别出的 5.1 / 7.1 通道标签。
3. **关于许可协议**
   - **AudioBridge** 本身采用 [MIT + NO CLAUDE License (MITNC-1.0)](LICENSE) 协议发布（[`LicenseRef-MITNC-1.0`](https://github.com/the-shop/mitnc)）。
   - 本项目自动拉取并发布的 FFmpeg 为 **LGPL Shared** 构建版本（来自 `BtbN/FFmpeg-Builds`），以延迟动态链接方式加载，遵守 **LGPLv3** 协议要求（详见发布包内 `ffmpeg\LICENSE.txt`）。
   - **Adobe Premiere Pro C++ SDK** 头文件不包含在本仓库中，需按 Adobe 官方许可协议单独下载。
