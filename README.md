# oes-a311d-hwaccel

**Amlogic A311D（带 NPU）/ S922X（OES Plus，无 NPU，自动跳过）在 fnOS（飞牛私有云）上的原生硬件编解码与 AI 加速。**

针对 OneThing Cloud OES 一类 A311D 设备，在 Linux 6.18 内核上重新打通 VPU 硬件编解码、NPU 推理与 GPU 状态面板。全部为 native aarch64 实现，不依赖厂商闭源用户态。

这是一套**可复现的适配方法 + 参考实现**：包含内核模块源码、galcore 驱动补丁、V4L2 编码前端、守护进程、前端注入脚本与验证探针；同时提供可直接安装的 fpk。目标平台为 fnOS 1.2.x（Debian 12 底座，内核 6.18.18.c1151 / c1191 / c1278）。

> **最新版本：v6.3.4（2026-12-12）**，见 [Releases](https://github.com/wangjunbo0625/oes-a311d-hwaccel/releases/latest)。
> 应用内「检查更新」读的就是该 release 列表，发版后自动可被检测到。

---

## 一、能力

| 单元 | 能力 | 实现要点 |
|---|---|---|
| **VPU 解码** | 11 种硬件可解格式统一入口：HEVC / H.264 / VP9 / VC-1 / AVS2 / AVS1 / MJPEG / MPEG-1 / MPEG-2 / MPEG-4 / H.264 MVC | `bin/oes-vdec.py`（纯 Python ctypes）一套状态机覆盖全格式 |
| **VPU 编码** | H.264 1080p ≈36fps（多路并发）；HEVC 1080p 8bit（Wave420L 48.9fps） | 自研 `oes_venc_m2m` + 用户态守护进程 |
| **NPU** | 相册人脸检测/识别，单次推理 5.7~5.9ms | galcore 6.4.6 适配 6.18 电源与内存模型 |
| **GPU** | Mali-G52 OpenCL 3.0；1080p tonemap 4.9ms、4K→1080p 缩放 3.3ms | 同芯片 `libMali.so` 注册为 ICD，安装期自动部署 |
| **前端** | 资源管理显示 GPU/VPU，硬件全通检测面板，检查更新 | 不改原厂文件的运行时注入 + unix socket 面板 |

关键实测口径（完整数据见 [编解码实测数据](docs/编解码实测数据.md)）：

- **4K50 10bit HDR 硬解 78 fps**（1.57× 实时，CPU 42%），解码不是瓶颈。
- **4K50 实时转码不可行**：瓶颈是 1080p 硬编 36 fps；4K50 → 1080p30 可行。
- 一条 ffmpeg 串「硬解+硬编」会 `-EINVAL`，须走 `oes-transcode` 三段式。

---

## 二、能力边界

### 2.1 芯片硬限制（A311D / S922X 这一代）

真正做不到的只有 4 项：**AV1、H.266/VVC、AVS3、RealVideo**。这几项的专用微码在这颗芯片上都不存在（RealVideo 厂商也未发驱动），属芯片代际限制，软件无法补齐。这不等于 Amlogic 平台做不到——更新的 S905X4 / S928X / A311D2 带 AV1 硬解，但属另一代硅。

判定来自对 QWRT 满血原厂固件的只读解包与微码矩阵取证，详见 [QWRT 解包取证与微码矩阵](docs/QWRT-解包取证与微码矩阵.md)。

### 2.2 当前不具备的能力

| 项 | 状态 | 说明 |
|---|---|---|
| **JPEG 编码** | 未验证 | 硬件节点已就绪（设备树已注入，`/dev/jpegenc` 生成），但用户态编码流程从未跑通，实际无输出 |
| **HEVC 10bit 编码** | 不可用 | 编码器只接受 8bit 输入，QWRT 同样做不到 |
| **杜比视界显示** | 不可用 | 解码与 RPU 元数据透传能力具备（与 QWRT 同源），但 eFuse 无 DV 授权 + hdmi-tx 禁用，板卡级限制；落地方案为剥 RPU/EL 解基础层，见 [杜比视界取证](docs/杜比视界-反编译取证.md) |
| **Vulkan / 应用层 GLES** | 不可用 | 显卡只提供私有接口、不给标准图形入口，游戏类图形加速用不了；仅 OpenCL 计算可用，见 [GPU OpenCL 排障](docs/GPU-OpenCL-排障与libMali方案.md) |
| **RealVideo 解码** | 不可用 | 这颗芯片缺 RealVideo 专用微码（固件），厂商也不公开新源码；接口源码虽随包交付，但无法实际解码 |

### 2.3 运行期注意

- **HEVC 8bit 仅冷态稳定**：连续快速建拆会话会撞守护进程「让路租约」，表现为下一轮 0 字节，等数十秒自动恢复。
- **AVS2 设备自带 ffmpeg 用不上**：无 avs2 解码器，需自编 ffmpeg 或独立 `avs2dec` 做离线转码。
- **前端注入依赖页面结构**：fnOS 升级后 chunk 名与模块导出顺序会变，需重新定位锚点。

### 2.4 硬件能力覆盖盘点

对这颗芯片的硬件单元与实际覆盖情况做一次盘点。NAS 场景下真正用得上的硬件加速已覆盖；未覆盖项要么芯片不支持，要么对 NAS 无实际收益。

| 硬件单元 | 状态 | 对 NAS 的价值 |
|---|---|---|
| 视频硬解 | 已覆盖 | 看片、转码的解码端，11 种格式，最核心 |
| 视频硬编 | 已覆盖 | 转码的输出端，H.264 / HEVC 多路；受芯片上限约束（1080p 36fps） |
| NPU | 已覆盖 | 相册人脸识别，比 CPU 快 |
| GPU OpenCL | 已覆盖 | HDR 调色、画质处理 |
| 缩略图链路 | 已覆盖 | 视频缩略图生成走硬解 + OpenCL |
| GE2D 2D | 可用但未作主通道 | 实测性能不划算 |
| 音频硬件解码 | 未接入 | 音频转码用 CPU 即可，接了无实际收益 |
| 硬件加密 | 未接入 | NAS 场景用不到 |
| JPEG 编码 | 未验证 | 硬件节点就绪，但用户态流程未打通 |
| Vulkan / 应用层 GLES | 不可用 | 显卡不提供标准图形入口，NAS 用不上 |
| AV1 / H.266 / AVS3 / RealVideo | 不可用 | 芯片缺专用微码，软件无法补齐 |
| HDMI 输出 | 不可用 | 板卡级禁用 |

性能边界：转码速度受硬编 1080p 36fps 这一芯片物理上限约束，4K50 实时转码不可行，不是调参能解决的。后续重点是**维护**——飞牛系统升级后前端注入与库替换可能失效，需要跟着修，而不是继续加新功能。

### 2.5 机型覆盖差异

- **OES / A311D**：主要开发与验证平台，带 NPU，上述能力均在此机型上实测。
- **OESP / S922X**：无 NPU，框架会自动跳过 NPU 相关逻辑。该机型的验证**远少于 A311D**，仅做过基础兼容性放行与少量实测；除 NPU 外的能力在 S922X 上未逐项验证，遇到差异请在 A311D 上复核后再反馈。

---

## 三、实现方法

按每个加速单元一条通路展开：

### NPU

6.18 由 genpd 管理 NNA 电源域：驱动取 `pm_runtime_get_sync` 后必须显式解复位（`devm_reset_control_get_optional_shared(dev, NULL)` + `reset_control_deassert()`）。64MB 池用 `dma_alloc_attrs(..., DMA_ATTR_FORCE_CONTIGUOUS)` 绕过 `MAX_ORDER`（4MB）限制，并补回被 `#ifndef NO_DMA_COHERENT` 剔除的 `dma` allocator。

### 编码

`oes_venc_m2m` 提供标准 V4L2 m2m（`/dev/video0`），ffmpeg 直接 `-c:v h264_v4l2m2m`；HEVC 走 Wave420L 上电链。驱动支持多实例并发，硬件内部时分复用。单条 ffmpeg 串硬解+硬编会争用 m2m 与 CMA，`oes-transcode` 因此按解码 → 中段 → 编码三段组织。

### 解码

`bin/oes-vdec.py`（ctypes）+ `oes-vdec-all`：全格式共用 `S_FMT → S_PARM → REQBUFS → 喂流 → SOURCE_CHANGE → G_FMT → CAP REQBUFS → STREAMON → DQBUF`。10bit 出口预加载 `lib/oes_vdec_fix.so`；DV 片源剥 NAL 62（RPU）/63（EL）解基础层。

### GPU 计算

OpenCL 不需要 EGL、也不需要 `/dev/dri`：把同芯片 `libMali.so` 放进 `$BASE/mali`，建 `libOpenCL.so.1 → libMali.so` 软链与 `mali.icd`，以 `OCL_ICD_VENDORS` 指向即枚举到 Mali-G52。`install_callback` 自动完成，`oes-ocl-run` 优先 libMali、无则回落 rusticl。

### 前端

`trim_nginx` 对 `index.html` 有完整性监视，因此不改它：走「整目录换名 `-oesNN`」、替换 chunk 文件名、只在语句边界追加可选分支，由开机服务在 nginx 前完成。面板用 `UnixThreadingHTTPServer` 监听 app.sock，`request_queue_size=128`。

### 打包

fpk 为 gzip tar：`manifest` / `ICON*.PNG` / `cmd` / `config` / `app.tgz`。`kos/<tag>/` 按内核版本存放模块，安装期覆盖同路径后做 ABI 预检。载荷部署到 `/usr/local/oes-hwaccel`，`VERSION` 由安装回调写入，作为版本权威来源。

---

## 四、目录结构

```
enc/       编码核心：V4L2 m2m 前端、守护进程、Wave420L(HEVC) 编码、上电脚本
src/       用户态修复 .so 源码：avfix / vdec_fix / cachecopy / lut3d / hdr / tm / swdec_fallback
           vdec_real_if.c（RealVideo 格式接口源码；芯片缺微码，无法实际解码）
vpu/       VPU 模块加载脚本与系统服务
npu/       NPU 人脸检测/识别（Python）+ JPEG 解码用户态
gpu/       GPU 驱动与 faux sysfs 节点
ocl/       GPU OpenCL（libMali ICD 配置）
panel/     状态面板服务（unix socket + 检测 API）+ 前端注入脚本
probes/    验证探针（VPU/NPU/GPU/编码能力）
bin/       CLI：oes-hwaccel / oesnpu / oesgpu / oes-vpu-verify
           oes-vdec.py 全格式解码器、oes-vdec-all 统一入口
           oes-gpu-ocl.sh、oes-venc-multi.py、oes-hdr-meta.py、oes-transcode
cmd/       安装 / 卸载回调
patches/   galcore 驱动补丁
kos/       按内核版本分档的模块集清单
docs/      BUILD / PITFALLS / VERSIONS + 取证与实测数据文档
```

---

## 五、编译

编码模块（需目标机内核 headers）：

```bash
sudo apt install linux-headers-$(uname -r) build-essential
cd enc && make
# 若 aml_*_aobus / amports_switch_gate 未定义：
make KBUILD_MODPOST_WARN=1
```

galcore 补丁：

```bash
# 取得 Vivante 6.4.6.2.5.3.2 原始源码后
patch -p1 --dry-run < patches/galcore-6.4.6-amlogic.patch
patch -p1              < patches/galcore-6.4.6-amlogic.patch
make -f Kbuild KERNEL_DIR=/lib/modules/$(uname -r)/build \
     SOC_PLATFORM=amlogic ARCH_TYPE=arm64 MODULE_NAME=galcore \
     KCFLAGS="-isystem $(gcc -print-file-name=include)" -j4
```

---

## 六、使用与验证

```bash
# 语法检查
bash -n vpu/*.sh enc/*.sh

# 探针（需 root；/dev/video* 为 root:video 640）
sudo ./probes/oes-vpu-verify.sh      # 期望 VERDICT=VPU_READY
sudo oes-npu-verify                  # 期望 VERDICT=NPU_READY（数据盘挂载后）
sudo ./probes/oes-verify.sh          # 综合自检

# HEVC 硬编（必须显式 -f hevc；.h264 会选错 muxer）
sudo ffmpeg -f lavfi -i 'testsrc=size=1920x1080:rate=30:duration=2' \
  -pix_fmt nv12 -c:v hevc_v4l2m2m -b:v 4M -frames:v 60 -f hevc -y /tmp/t.hevc
ffprobe /tmp/t.hevc
```

安装：应用中心 → 手动安装 → 选 fpk。装完自动重启（延时 120 秒），重启后 GPU/NPU 才接管。覆盖安装须走 UI「手动安装」。

---

## 七、版本历史

共计 111 个交付版本（2026-09-29 → 2026-12-12）。按代际折叠，默认展开最新一代。

<details open>
<summary><b>六代 · v6.0.0 – v6.3.4</b>（2026-11-28 ~ 12-12）<br/><sub>通用机型探测 / NPU 恢复 / HEVC 硬编 / OpenCL / 应用入口与面板 / Python 解码器随包 / GE2D 实测</sub></summary>

| 版本 | 日期 | 内容 |
|---|---|---|
| **v6.3.4** | 12-12 | GE2D 实机验证数据纳入 README；RealVideo 接入源码随包 |
| **v6.3.3** | 12-10 | `oes-vdec.py` 正式纳入 fpk |
| **v6.3.2** | 12-10 | 4K50 实测数据纳入 README；Python 解码器 ABI 修复与端到端验证 |
| **v6.3.1** | 12-09 | GPU OpenCL 安装即生效 + 应用入口/面板四项完善 |
| **v6.3.0** | 12-09 | 去风扇版 + 硬件全通检测面板 + GPU 判据修正 |
| **v6.2.19** | 12-04 | 固件路径：安装期直建 wave/monet.bin 软链 |
| **v6.2.18** | 12-04 | NPU 假负载修复 |
| **v6.2.17** | 12-04 | 升级链路加固：kernelfile 回滚与软链 |
| **v6.2.16** | 12-03 | c1278 HEVC 硬编恢复（vcopy 物理地址范围） |
| **v6.2.15** | 12-02 | NPU 真推理恢复：genpd 上电 + 解复位 + 64MB 池 |
| **v6.2.14** | 12-02 | c1278 收尾（模块集与加载分档） |
| **v6.2.13** | 12-02 | 适配 fnOS 1.2.1202 / 内核 c1278 |
| **v6.2.12** | 12-02 | 修「应用介绍」空白（desc 单行化 + manifest 模板） |
| **v6.2.11** | 12-02 | 修正应用介绍文案 |
| **v6.2.10** | 12-02 | 升级不再弹「Failed to fetch」+ 前端零中断 |
| **v6.2.9** | 12-02 | 升级收尾修复 + 载荷净化 |
| **v6.2.8** | 12-01 | 覆盖安装链路打通 |
| **v6.2.7** | 12-01 | 修升级卡 35% |
| **v6.2.6** | 12-01 | 支持不卸载直接覆盖安装 |
| **v6.2.5** | 11-30 | 修卸载后前端未回滚 |
| **v6.2.4** | 11-30 | 首页 GPU 磁贴恢复左右对半环 |
| **v6.2.3** | 11-28 | 修 Web 资源管理「网络异常」 |
| **v6.2.2** | 11-28 | 重启后硬编整链复验通过 |
| **v6.2.1** | 11-28 | 修备份区选到伪卷 |
| **v6.2.0** | 11-28 | 真机报错清零：编码器节点补 clocks |
| **v6.1.0** | 11-28 | 从「机型名单」改为「能力探测」 |
| **v6.0.2** | 11-28 | 选盘必须比设备号 + 备份区判据 |
| **v6.0.1** | 11-28 | 真机实测 OES Plus 后修三处硬缺陷 |
| **v6.0.0** | 11-28 | 正式大版号：OES + OESP 双机型同包 |

</details>

<details>
<summary><b>五代 · v5.9.x 及更早</b>（2026-09-29 ~ 11-28）<br/><sub>相册人脸 / GPU 与 NPU 面板 / 硬编与转码守护 / 双内核 / 原生界面注入</sub></summary>

早期版本涵盖 5.9.0 ~ 5.9.40 及 2.x / 3.x / 4.x 各代，逐版明细见 [docs/VERSIONS.md](docs/VERSIONS.md) 与各版本 release。

| 版本 | 日期 | 内容 |
|---|---|---|
| **v5.9.40** | 11-28 | OESP/S922X 兼容：通用 Amlogic 机型放行 |
| **v5.9.39** | 11-24 | 汇总加固 + GPU 虚假占用修复 + 多系统版本适配 |
| **v5.9.38** | 11-19 | 前端注入自动探测结构 |
| **v5.9.37** | 11-18 | GPU 环换新版 panfrost 恢复 /dev/dri |
| **v5.9.36** | 11-18 | 投放 pyjpeg 与修好的 swapfile 服务 |
| **v5.9.35** | 11-18 | 修 NPU 守卫误判 |
| **v5.9.34** | 11-17 | 修安装校验失败 + 回调被重启打断 |
| **v5.9.33** | 11-17 | 原生界面 GPU/VPU 对半环 + 自动注入 |
| **v5.9.28** | 11-17 | 修 NPU 卡片开机消失 |
| **v5.9.27** | 11-17 | GPU 环左右对半显示 GPU/VPU |
| **v5.9.26** | 11-16 | 飞牛原生资源管理显示 VPU |
| **v5.9.24** | 11-16 | 双内核兼容收口 |
| **v5.9.23** | 11-13 | 双内核兼容补丁 |
| **v5.9.22** | 11-13 | c1151 与 c1191 两套模块按内核选择 |
| **v5.9.21** | 11-13 | 适配 fnOS 1.2.1010 / 内核 c1191 |

更早版本（2.x ~ 5.8.x）见 [docs/VERSIONS.md](docs/VERSIONS.md)。

</details>

---

## 八、免责声明

本项目会修改系统内核模块、设备树与系统服务，**存在导致设备无法启动的风险**。所有改动请先在可恢复的设备上验证，并自行备份 `/boot` 与 `/lib/modules`。作者不对任何数据丢失或设备损坏负责。

## 九、接手开发

本仓库是源码与方法，也提供可安装的 fpk（见 Releases）。要动手，先读：

| 文档 | 内容 |
|---|---|
| [docs/BUILD.md](docs/BUILD.md) | 从源码到 fpk 的完整链路：载荷结构、manifest 规则、编译、打包、验证 |
| [docs/PITFALLS.md](docs/PITFALLS.md) | 工程注意事项（含测试方法） |
| [docs/VERSIONS.md](docs/VERSIONS.md) | 版本对应关系、能力边界、未解决项 |
| [docs/QWRT-解包取证与微码矩阵.md](docs/QWRT-解包取证与微码矩阵.md) | 硬解码边界的一手取证 |
| [docs/杜比视界-反编译取证.md](docs/杜比视界-反编译取证.md) | DV 能力与显示限制取证 |
| [docs/GPU-OpenCL-排障与libMali方案.md](docs/GPU-OpenCL-排障与libMali方案.md) | GPU 栈排障与方案 |
| [docs/编解码实测数据.md](docs/编解码实测数据.md) | 全量实测数据表 |

`packaging/` 下有一份真实可用的 `manifest` 和参数化打包脚本 `pack.sh`。

本仓库**不包含**：厂商固件（`monet.bin` 等）、NPU 模型、闭源用户态库、Vivante gcHAL 6.4.6.2.5.3.2 原始源码、编译产物（`*.ko` / `app.tgz` / `*.fpk`）。缺这些不影响阅读，但要打出可安装的包须自行补齐。

最小上手路径：

```bash
# 在目标设备上原生编译（不是交叉编译）
sudo apt install build-essential linux-headers-$(uname -r)
cd enc && make
DRY=1 BASE=/path/to/payload bash packaging/pack.sh      # 校验 manifest
BASE=/path/to/payload OUT=/path/to/output bash packaging/pack.sh   # 打包
# 应用中心 → 手动安装 → 选 fpk → 验证
sudo ./probes/oes-vpu-verify.sh
```

## 十、许可证

- 本项目自研代码：GPL-2.0（内核模块须与内核许可兼容）
- `patches/` 下补丁作用于 Vivante galcore（GPL-2.0），遵循上游许可
- 第三方组件与商标归各自所有者；本项目与 Amlogic、Vivante、飞牛 fnOS 均无隶属关系

---

**致谢**：Linux kernel、Vivante gcHAL 6.4.6、V4L2 mem2mem 框架，以及所有把工程细节公开写下来的人。
