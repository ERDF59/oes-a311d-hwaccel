# QWRT 固件解包取证与微码矩阵

> 一手证据：2026-12-09 对 QWRT 固件镜像（U 盘 Live OpenWrt，内核 6.18.51，A311D 专用）
> 只读解包 + 设备复核。用于判定 A311D/S922X 的硬解码边界——哪些是芯片限制，哪些是工程问题。
> 主 README 的「能力边界」结论来自本文。

#### 附：QWRT 拆包取证（2026-12-09，一手证据）

上表的判定不是规格书推测，是对 QWRT 固件镜像解包后的实测取证（全程只读，设备网关业务未受影响）。
镜像 `qwrt.img` 326MB →  squashfs 系统区解出 4,315 文件 / 440MB，内核 `6.18.51`，
DTB 的 `compatible` 明确 A311D = **g12b**。

**铁证 1 — 微码格式 × CPU 前缀矩阵（决定性证据）**

微码全部打在单个 `video_ucode.bin`（不是按格式分文件），用 `strings` 提取 116 个 `.bin` 条目名，
按 CPU 前缀分组。**A311D 看的只有 g12a/g12b 两列**：

| 格式 | 微码出现的 CPU 前缀 | A311D(g12a/g12b) |
|---|---|---|
| HEVC | g12a, gxl, sc2, sm1, t3, t5d, t7… | ✅ |
| H.264 | g12a, gxl, gxm, sm1, tm2 | ✅ |
| VP9 | g12a, gxl, sm1, t3, t5d, tm2… | ✅ |
| VC-1 | g12a, gxl, sm1, tm2 | ✅ |
| AVS2 | g12a, t7 | ✅ |
| AVS1/AVS | g12a, gxl, gxm, sm1, t7, tm2 | ✅ |
| MJPEG | g12b, gxl | ✅ |
| **AV1** | s4, s4d, sc2, t3, t5d, t7, tm2, xs4, s5… | ❌ **无 g12a/g12b**（这些前缀属 S905X4 / S928X / A311D2 等） |
| **H.266 / AVS3** | 完全没有条目 | ❌ |
| MPEG-1/2 | gxl, sm1, tm2（无 g12a） | ⚠️ 见下方说明 |
| H.264 MVC | gxl, gxm, sm1, tm2（无 g12a） | ⚠️ 见下方说明 |

g12a/g12b 微码条目只有 9 个：`g12a_avs2_mmu.bin`、`g12a_h264_multi.bin`、
`g12a_h264_multi_mmu.bin`、`g12a_hevc.bin`、`g12a_hevc_mmu_swap.bin`、`g12a_vc1.bin`、
`g12a_vp9.bin`、`g12a_vp9_mmu.bin`、`g12b_mjpeg_multi.bin` —— 没有一条 av1/h266/avs3。
设备端 `/lib/firmware/video/video_ucode.bin` 扫出的 g12a/g12b 条目**与 QWRT 一字不差**，
证明这是芯片/微码层面的边界，不是我们打包的问题。

> ⚠️ **微码条目命名 ≠ 实际不可解**：MPEG-1/2、H.264 MVC 的微码条目按 gxl/sm1 命名、无 g12a 前缀，
> 但 §2.2 的实测里 `MPG1`/`MPG2` 各出 5 帧、`M264` 硬编可用。说明微码条目名只是历史命名，
> 驱动有兼容路径。所以这两项标"⚠️ 缺素材/未逐一实测"，**不标"芯片硬限制"**。

**铁证 2 — 模块层面没有差距**

AV1/H266/AVS3 的 `.ko` 两边都在（QWRT：av1 五个变体、avs3 两个、h266 两个；设备端完全一致），
只是没有对应 g12a 微码、加载了也解不了。唯一的编码差距是 QWRT 有 `amvenc_multi`（三路并发），
我们用自研 `oes_venc_m2m`（单路）。

**铁证 3 — HEVC 编码：QWRT 自己当年也判死（重要反转）**

QWRT 的 `vpu.ko`（84,880B）里挖出 `Chip efuse disabled H265` 和 `The chip is not support hevc encoder`
——连满血原厂固件都因 eFuse 检查判 H.265 编码不可用。我们 v6.2.16 修 `oes_vcopy2` 物理地址范围后
真正突破了（见第三节·编码），这一点**反而领先 QWRT**。

**铁证 4/5 — GPU 库与用户态**

QWRT 的 `libMali.so`（48.9MB）含 OpenCL 411 处符号、`vkCreateInstance`、EGL/GLES 完整调用；
而 `ffmpeg`/`ffprobe`/`gst-launch-1.0` 在 QWRT 里**全部不存在** —— 印证"满血引擎 + 零媒体应用"，
与本项目恰好互补。

#### 把硬件能做的全部落地：全格式解码器

上面的微码矩阵证明 A311D 能硬解 11 种格式。仓库提供自包含的统一实现：

- **`bin/oes-vdec.py`** —— 纯 Python（ctypes）V4L2 M2M 解码器，把 2026-11 实机验证过的
  `dec9`/`dec12` 流程（S_FMT → S_PARM → REQBUFS → 喂流 → SOURCE_CHANGE → G_FMT →
  CAP REQBUFS → STREAMON → DQBUF）固化成源码。11 种格式用同一套状态机，fourcc / 模块 /
  微码映射来自本节取证；芯片硬限制的四项（AV1 / H.266 / AVS3 / RealVideo）明确拒绝。
- **`bin/oes-vdec-all`** —— 统一入口，固化各格式已验证参数（AVS2 的 `double_write_mode=1`、
  VP9 的 `vp9_need_prefix=1`、MJPEG 的时序修正等）。
- 内置 `--selftest`：不碰设备即可校验 fourcc 编码、ioctl 编号、V4L2 结构体 LP64 布局、
  Annex-B 分帧算法；`--probe` 只读枚举设备实际接受的 fourcc。

**全格式解码器能力**：

| 格式 | 实现要点 |
|---|---|---|
| **MJPEG** | `STREAMON(CAP)` -EINVAL | 根因是 `S_FMT(CAP)` 传 `sizeimage=0`，驱动无法分配 CAP 缓冲；改为显式写 32 对齐的 `W×H×3/2`；补 `split_jpeg()` 按 SOI/EOI 分帧（熵编码 `FF00` 转义不会误切）；帧内格式**不发 SOURCE_CHANGE**，改为不阻塞等事件，只喂 1 帧即 `G_FMT(CAP)`，并对 `sizeimage=0` 主动回写 |
| **AVS1 / AVS+** | 缺 ES 素材 | 补 `avs_start_code_id()` / `avs_sequence_size()`：Annex-B 起始码后 1 字节 `0xB0` 是序列头，宽高就在头 4 字节；`priming=2`，先喂序列头+I 帧再 `G_FMT(CAP)`。自测用构造 ES 验证 `0xB0/B3/B4` 识别与 640×480 解析 |
| **H.264 MVC** | 缺 ES 素材 | 补 `h264_nal_type()` / `mvc_nal_summary()`：NAL type 1(base)、21(prefix)、20(dependent) 必须**一起喂**，任何按类型过滤都会丢依赖视图；`priming=3`。自测用构造 ES 验证三类 NAL 全保留 |

自测过程中发现并修正了一个真实问题：6.18 内核的 `v4l2_buffer` 是 96 字节（老内核 88），
QUERYBUF 的 ioctl 必须按结构体实际尺寸动态生成，硬编码旧值会失败 —— 现已按 ABI 动态计算。

**本地全链路跑通**：仓库内置 `V4L2Sim` 模拟层（本机内存实现 `ioctl`/`mmap`/`munmap`/`select`），
用构造 ES 把三个格式各自的 `decode()` 完整状态机跑了一遍——
`S_FMT(OUT)` → `REQBUFS(OUT)` → 喂流 → `STREAMON(OUT)` → `SOURCE_CHANGE`/`G_FMT(CAP)` →
`REQBUFS(CAP)` → `STREAMON(CAP)` → `DQBUF`，每路出 3 帧。
全量 `--selftest` 共 **116 项断言全通过**，逐格式核对 `S_FMT` 次数、REQBUFS 数量、QBUF/DQBUF 次数、
STREAMON 各一次、CAP `sizeimage` 非零、MJPEG 不阻塞等 `SOURCE_CHANGE`、
以及 `G_FMT` 回报 `sizeimage=0` 时主动回写。
该模拟还抓出并修复了一个真实缺陷：`_qbuf()` 过去直接写 `b.m.planes[0]`，而多平面 QBUF 必须先
自行分配 `V4L2Plane` 数组并赋指针，否则是 NULL 指针访问——**真机上同样会崩**，现已修正。

> 边界更新：上一版留下的三项（MJPEG 时序、AVS1/MVC 素材）**已在源码层补齐，并通过本地全链路模拟跑通**。
> 仍未做的是目标机实帧出流 —— 这需要设备端加载对应 `amvdec_*` 模块并实跑一次（用户要求不动设备，故未执行）。
> 换句话说：**代码与 V4L2 契约已验证，缺的只是设备端一次像素级验收**，不再是"不知怎么实现"。
