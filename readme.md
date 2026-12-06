# 🎬 x265 Enhanced Builds for Windows/MSYS2

[![Build](https://github.com/neil1123-cc/x265/actions/workflows/build.yml/badge.svg)](https://github.com/neil1123-cc/x265/actions/workflows/build.yml)
[![Release](https://img.shields.io/github/v/release/neil1123-cc/x265?include_prereleases)](https://github.com/neil1123-cc/x265/releases)
[![License](https://img.shields.io/github/license/neil1123-cc/x265)](COPYING)

本仓库基于 MulticoreWare x265，为 Windows 提供 64 位预编译编码器，并维护 MSYS2 CLANG64 构建和发布流程。Windows 发布包支持通过 FFmpeg/LAVF 读取常见媒体文件，可输出 HEVC 裸流、MKV、MP4 和 GOP 分段。仓库还维护来自 Yuuki 和 Kyouko 的编码与工具增强。

源码已同步至上游 x265 4.3，包含注视点编码和选择性 MCSTF 等上游变更。 [x265 4.3 发布说明](https://github.com/Multicorewareinc/x265/blob/4.3/doc/reST/releasenotes.rst#version-43)

## 📦 下载与快速上手

发布包包含独立的 8-bit、10-bit、12-bit CLI，以及支持三种位深的 all-in-one CLI。请在发布页选择与 CPU 对应的 Windows 编码器包。 [📥 下载 Windows 编码器](https://github.com/neil1123-cc/x265/releases)

💡 **首次使用建议选择 `x86-64` 包**，文件名形如 `x265-win64-x86-64-clang.<版本>.7z`。解压后，在 PowerShell 中进入解压目录，将示例中的 `input.y4m` 换成实际输入路径。以下命令分别输出 HEVC 裸流、MKV 和 MP4。

```powershell
./x265-win64-x86-64-all.exe input.y4m -o output.hevc
./x265-win64-x86-64-all.exe input.y4m -o output.mkv
./x265-win64-x86-64-all.exe input.y4m -o output.mp4
```

### 选择 CPU 构建

专用构建可能使用目标微架构的指令集。请按具体处理器型号选择，型号或兼容性不确定时使用 `x86-64`。

| 构建目标 | 目标微架构 | 常见平台示例 |
| --- | --- | --- |
| `x86-64` | 通用 x86-64 | Intel 和 AMD 的 64 位平台 |
| `haswell` | Intel Haswell | Core i7-4770 |
| `skylake` | Intel Skylake | Core i7-6700 |
| `alderlake` | Intel Alder Lake | Core i7-12700K |
| `raptorlake` | Intel Raptor Lake | Core i7-13700K |
| `arrowlake` | Intel Arrow Lake | Core Ultra 200S |
| `znver2` | AMD Zen 2 | Ryzen 5 3600、EPYC Rome |
| `znver3` | AMD Zen 3 | Ryzen 5 5600、EPYC Milan |
| `znver4` | AMD Zen 4 | Ryzen 7 7700X、EPYC Genoa |
| `znver5` | AMD Zen 5 | Ryzen 9 9950X |

## 🎞️ 输入、输出与编码参数

### 输入

- **FFmpeg/LAVF** 用于读取常见媒体容器和视频格式。Windows 发布包默认启用。
- **AviSynth 和 VapourSynth** 用于读取 AVS、VPY 脚本。Windows 发布包默认关闭这两种输入，可在源码构建时分别启用 `ENABLE_AVISYNTH` 和 `ENABLE_VPYSYNTH`。

### 输出与 GOP 分段

输出格式由文件扩展名选择。`.hevc` 输出 HEVC 裸流，`.mkv` 输出 Matroska，`.mp4` 由 L-SMASH 直接封装。

`.gop` 输出来自 Yuuki 和 Kyouko 的增强，用于先按 GOP 写入分段，再封装成 MP4。请另行准备 `gop_muxer.exe`，并将它放在当前目录。 [gop_muxer 项目](https://github.com/msg7086/gop_muxer)

```powershell
./x265-win64-x86-64-all.exe input.y4m -o output.gop
./gop_muxer.exe output.gop
```

| 生成文件 | 内容 |
| --- | --- |
| `output.gop` | 分段清单，引用视频参数、码流头和各分段文件 |
| `output.options` | 封装参数，包括分辨率、帧率、时间基、SAR 和色彩信息 |
| `output.headers` | VPS、SPS、PPS 等 HEVC 码流头 |
| `output-000000.hevc-gop-data`、`output-000001.hevc-gop-data` 等 | 按 IDR/GOP 切分的 HEVC 数据，包含 PTS 和 DTS |

移动输出时，请保留清单和它引用的文件，并保持原有相对路径。`gop_muxer` 可接受一个或多个清单。单文件输出时传入一个即可，例如 `output.gop` 会生成 `output.mp4`。

⚠️ **同名 MP4 已存在时，`gop_muxer` 会直接覆盖。**

### 常用编码参数

| 方向 | 参数示例 |
| --- | --- |
| AQ 与视觉优化 | `--aq-motion`、`--selective-sao` |
| GOP、前瞻与场景切换 | `--gop-lookahead`、`--lookahead-slices`、`--hist-scenecut`、`--scenecut-bias`、`--fades`、`--radl` |
| 码控与直播 | `--strict-cbr`、`--vbv-live-multi-pass`、`--abr-ladder` |
| 码流与 SEI | `--single-sei`、`--max-ausize-factor`、`--log2-max-poc-lsb` |
| 运动估计与时域分层 | `--threaded-me`、`--temporal-layers` |
| 日志与进度显示 | `--log-file`、`--log-file-level`、`--stylish` |
| 兼容性 | `--allow-non-conformance` |

运行 `--fullhelp` 可查看当前构建支持的参数及其默认值。

```powershell
./x265-win64-x86-64-all.exe --fullhelp
```

## 🛠️ 从源码构建

Windows 发布流程在 MSYS2 `CLANG64` 环境中运行，使用 clang、lld、libc++ 和 ThinLTO。源码采用 GNU++20，即启用 GNU 扩展的 C++20。

| 工具 | 要求 |
| --- | --- |
| CMake | 4.0 或更新版本 |
| Ninja | 本地示例与发布流程的构建工具 |
| NASM | 启用 x86 汇编时需要 2.13.0 或更新版本 |

### 发布依赖

CI 负责安装、构建或缓存下列依赖。本地构建前，请根据启用的 CMake 选项准备对应库。

| 依赖 | CI 来源 | 用途 |
| --- | --- | --- |
| FFmpeg | `ffmpeg-ref` | 提供 LAVF 输入、测试素材生成和 `ffprobe` 校验。 |
| L-SMASH | `vimeo/l-smash` 的固定提交 | 提供 MP4 封装。CI 跟踪上游 `master`，固定到具体提交，应用仓库补丁后构建并运行冒烟测试。 [L-SMASH 补丁](.github/patches/l-smash-clang-coff-refptr.patch) |
| mimalloc | `mimalloc-ref` | 发布构建默认启用，CI 每次从源码编译。 |
| obuparse | `obuparse-ref` | 提供 L-SMASH 所需的 AV1 OBU 解析辅助功能。安装产物按 ref 和缓存后缀缓存。 |
| GOP muxer | `msg7086/gop_muxer` 的固定提交和仓库补丁 | Build 缓存安装产物，并在冒烟测试中用它将 GOP 分段封装为 MP4 后校验。 |

依赖的版本引用由 Windows 依赖配置和更新工作流维护。 [Windows 依赖配置](.github/actions/setup-windows-deps/action.yml) · [Update Dependencies](.github/workflows/update-deps.yml)

### 本地构建示例

在 MSYS2 `CLANG64` 终端运行以下命令。示例假设 FFmpeg、L-SMASH 和 mimalloc 已安装到 CMake 可发现的路径，生成单独的 8-bit CLI。发布包的 all-in-one CLI 还需构建并链接其他位深的库。 [多位深构建配置](.github/workflows/build.yml#L1618)

```bash
git clone https://github.com/neil1123-cc/x265.git
cd x265

cmake -GNinja source -B build/local-8bit \
  -DCMAKE_PREFIX_PATH=/usr/local \
  -DTARGET_CPU=x86-64 \
  -DENABLE_SHARED=OFF \
  -DENABLE_LAVF=ON \
  -DENABLE_STATIC_LAVF=ON \
  -DENABLE_MKV=ON \
  -DENABLE_LSMASH=ON \
  -DUSE_MIMALLOC=ON \
  -DENABLE_UNITY_BUILD=ON \
  -DCMAKE_ASM_NASM_FLAGS=-w-macro-params-legacy

ninja -C build/local-8bit
```

### 验证 GNU++20 配置

顶层 CMake 统一设置 `CMAKE_CXX_STANDARD=20`、`CMAKE_CXX_STANDARD_REQUIRED=ON` 和 `CMAKE_CXX_EXTENSIONS=ON`。子目录应继承这些设置，避免重复指定 `CXX_STANDARD` 或手写 `-std=`、`/std:`。调整 C++ 标准时，请从顶层配置入手，并同步更新 CI 校验。 [顶层 CMake 配置](source/CMakeLists.txt)

下面的检查从 `compile_commands.json` 验证实际编译命令中的标准及告警参数。

```bash
cmake -GNinja source -B build/cxx20-check \
  -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_SHARED=OFF \
  -DENABLE_CLI=ON \
  -DENABLE_ASSEMBLY=OFF \
  -DENABLE_CXX20_WARNING_SCAN=ON \
  -DWARNINGS_AS_ERRORS=ON \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON

python .github/scripts/check_compile_commands.py build/cxx20-check \
  --required-flag=-Wdeprecated \
  --required-flag=-Werror \
  --forbidden-flag-substring=-Wno-deprecated

python .github/scripts/check_ci_guards.py --repo-root .
```

### 常用 CMake 选项

| 选项 | 说明 |
| --- | --- |
| `TARGET_CPU` | 目标 CPU 微架构 |
| `ENABLE_LAVF` | 启用 FFmpeg/LAVF 输入 |
| `ENABLE_STATIC_LAVF` | 静态链接 LAVF 相关组件 |
| `ENABLE_MKV` | 启用 MKV 输出 |
| `ENABLE_LSMASH` | 启用基于 L-SMASH 的 MP4 输出 |
| `USE_MIMALLOC` | 启用 mimalloc |
| `ENABLE_UNITY_BUILD` | 启用 unity build |

## 🧪 CI 与发布验证

`Build` 负责本仓库的 PR 检查、Windows 构建和标签发布。发布任务要求 Windows 构建、CI 校验、Clang C++20 告警扫描，以及 Windows 和 Linux 的 GCC 编译命令诊断通过。 [Build 工作流](.github/workflows/build.yml)

- **封装和运行检查**覆盖 L-SMASH 补丁与构建、多位深 CLI，以及 HEVC 裸流、MKV、MP4、LAVF 输入和 GOP 分段的冒烟测试。MP4 用例包括 open-GOP、CRA、strict CBR 限制、时间基和封装边界。
- **Clang C++20 告警扫描**覆盖 8-bit、12-bit 和 unity build CLI，LAVF/L-SMASH 依赖配置及其汇编版本，共享库、多位深辅助库、链接后的 all-in-one CLI、CPU 目标和 TestBench。检查 GNU++20、位深宏和告警参数，并用 zimg、12-bit、带汇编的依赖配置、共享库和 all-in-one 构建执行轻量编码测试。
- **GCC 编译命令诊断**在 Windows MinGW 下覆盖 CLI、8-bit 和 12-bit 纯库构建以及链接后的 all-in-one CLI，在 Linux 下覆盖核心库。检查 GNU++20、迁移告警和位深宏，并识别编译命令退回旧标准的情况。
- **Linux Clang sanitizer**使用 ASan/UBSan 构建 8-bit CLI，检查编码输出、重建帧、CSV 和 sanitizer 报告。
- **X265 CI** 可手动运行 Linux 8/10/12-bit 构建、TestBench、multilib 链接和扩展编码测试，适合在同步上游、调整编码核心或发版前运行。 [X265 CI 工作流](.github/workflows/ci.yml)

修改 GNU++20 策略时，请同步更新配置、编译命令与发布依赖的检查；profiling 构建也会检查实际编译命令。 [CMake 校验](.github/scripts/check_cmake_cxx20_contract.py) · [编译命令校验](.github/scripts/check_compile_commands.py) · [告警扫描脚本](.github/scripts/cxx20_scan_helpers.sh) · [发布依赖校验](.github/scripts/check_release_needs.py)

## 📊 Profiling 与 PGO

Profiling 构建和 `llvm-profdata` 产物用于采集 profile、维护 PGO 数据和验证工具链。使用预编译 CLI 编码时，只需下载对应的编码器包。 [Build Profiling](.github/workflows/build-profiling.yml)

- **生成**。基线工作流为 `x86-64` 训练 `8b-lib`、`12b-lib` 或 `all`。`all` 使用同一插桩 CLI，三个 runner 分别执行 8、10、12-bit 的 21 项训练，再用随构建打包的 LLVM 工具合并 63 份原始 profile。关闭手动运行的 `publish` 可下载和审阅合并产物。启用时，工作流按目标分支排队发布，新数据进入 `profiles/0.profdata`，四个槽按从新到旧 `4:3:2:1` 加权。 [基线 PGO 工作流](.github/workflows/build-pgo.yml)
- **选择**。普通 Build 优先读取 `profdata-<cpu>-all`。目标 CPU 分支缺失或校验失败时，回退到 `profdata-x86-64-all`。专用构建使用对应的 `-march=<cpu>`，分支的元数据必须包含匹配的 `target_cpu`。分支推送、手动和 tag 构建共用这条选择链。 [Build 的 PGO 配置](.github/workflows/build.yml#L1198)
- **校验**。元数据记录源提交、目标 CPU、LLVM profdata 工具链、布局，以及 FFmpeg、mimalloc、obuparse、L-SMASH 和 GOP muxer 的依赖缓存键。CPU 专用数据通常由本地脚本基于 Build Profiling 产物生成，使用 FFmpeg 缓存后缀 `profiling-v1-clang`，基线使用 `pgo-v1-clang`。工具链或源提交不同时会在构建摘要中提示。必需元数据或依赖缓存信息校验失败时，Build 会拒绝使用该份数据。 [元数据校验脚本](.github/scripts/check_profdata_metadata.py)

## 🙌 来源与致谢

- MulticoreWare 维护的官方编码器。 [x265 上游仓库](https://github.com/Multicorewareinc/x265)
- 本仓库的编码与工具增强来源。 [x265-Yuuki-Asuna](https://github.com/msg7086/x265-Yuuki-Asuna) · [AmusementClub/x265（Kyouko）](https://github.com/AmusementClub/x265)
- 媒体输入、MP4 封装、GOP 分段合并和内存分配所用的工具与库。 [FFmpeg](https://ffmpeg.org/) · [vimeo/l-smash](https://github.com/vimeo/l-smash) · [gop_muxer](https://github.com/msg7086/gop_muxer) · [mimalloc](https://github.com/microsoft/mimalloc)

## 📄 许可证与问题反馈

x265 使用 GNU GPL v2 许可证。商业授权请查阅 MulticoreWare 上游项目说明。 [COPYING](COPYING) · [x265 上游仓库](https://github.com/Multicorewareinc/x265)

本仓库的补丁、构建脚本和发布包问题请提交到本仓库。上游编码器问题请反馈给 MulticoreWare。 [本仓库 Issues](https://github.com/neil1123-cc/x265/issues) · [上游 Issues](https://github.com/Multicorewareinc/x265/issues)
