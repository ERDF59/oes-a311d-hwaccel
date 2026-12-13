# GPU OpenCL：系统图形栈排障与 libMali 方案

> 一手证据：2026-12-09 实机探测 fnOS 预装图形栈（rusticl/panfrost/vulkan 全部不可用），
> 及用同芯片 ARM 原厂 `libMali.so` 作 OpenCL ICD 的解法。
> 自 fpk v6.3.1 起安装期自动部署，本文保留排障过程与原理。

### 2.7 GPU OpenCL：系统栈是坏的，但 Mali-G52 能救活（2026-12-09 实机验证）

**先明确一点**：这台机器有 GPU 计算能力，障碍在**系统预装的图形栈不可用**。

| 检查项 | 实测结果 |
|---|---|
| `/etc/OpenCL/vendors/rusticl.icd` | 内容 `libRusticlOpenCL.so.1`，**该文件不存在** ⇒ `clinfo -l` 0 平台 |
| `/dev/dri/` | **整个目录不存在**（headless，无 DRM render node） |
| Mesa `panfrost_dri.so` | 在，但 panfrost 是 DRM 驱动，**必须 `/dev/dri/renderD*`** ⇒ 无法加载 |
| `vulkaninfo --summary` | 唯一设备 `llvmpipe (LLVM 15.0.6)`，`deviceType=CPU` —— 是 CPU 软实现 |
| `oes-gpu-compute info` | `GL_RENDERER=llvmpipe`、`software_render=yes`；640×360 单帧 **289.86ms** |
| `/dev/mali0` | **存在**（major 10,260，kbase 专有节点）——硬件本身没问题 |

也就是说：Mali-G52 硬件在，`mali_kbase` 也在，但没有任何用户态栈愿意对接它
（Mesa 全家只认 DRM，而 kbase 不是 DRM 框架设备）。

**解法：用同芯片的 ARM 原厂 `libMali.so` 作 OpenCL ICD**

关键洞察是 **OpenCL 不需要 EGL、不需要 `/dev/dri`**——ARM 的 OpenCL 实现直接走 kbase。
只要把它注册成 ICD，就能枚举到设备。

> ★ **自 fpk v6.3.1 起这一步是安装期自动完成的**，用户装完包即有 GPU OpenCL，无需任何命令：
>
> - `install_callback` 的 4.4b 段把载荷里的 `mali/libMali.so` 部署到 `/usr/local/oes-hwaccel/mali`
>   （建 5 条软链 + 写 `mali.icd`），并在安装日志打 `[OCL2]` 自检结果；失败只记日志不阻断安装。
> - `oes-ocl-run` 改为**优先 libMali**（无 libMali 才回落原 rusticl 前缀），
>   于是 `oes-hdr-ocl-tm` 等所有 OpenCL 调用方自动切换，不必逐个改工具。
> - 卸载会 `rm -rf $BASE/mali`，不留残留。
>
> 下面的手工命令只用于重装 / 体检 / 换 libMali 版本时：

```bash
# 1) 安装（若已有包内自动部署，可跳过）
oes-gpu-ocl.sh install /path/to/libMali.so

# 2) 探测
oes-gpu-ocl.sh probe
#   Platform #0: ARM Platform
#    `-- Device #0: Mali-G52 r0p0
#   结论: GPU OpenCL 可用

# 3) 基准
oes-gpu-ocl.sh bench
```

原理就三行：把 `libMali.so` 放到 `$MALI_DIR`，建 `libOpenCL.so.1 → libMali.so` 软链，
写 `mali.icd`，然后 `OCL_ICD_VENDORS=$MALI_DIR LD_LIBRARY_PATH=$MALI_DIR` 启动。
**不覆盖系统任何库**，卸载只删该目录。

**实测性能（Mali-G52 r0p0 / OpenCL 3.0 / 2 CU / 3.58 GiB）**

| 测试 | 结果 | 对比 |
|---|---|---|
| 小 kernel 正确性 | PASS（`a[i]=2i+1` 全对） | — |
| 1080p HDR tonemap (half4→uchar4) | **4.898 ~ 5.436 ms/帧 = 184~204 fps** | CPU 链 131.8 ms/帧 |
| 4K→1080p 点采样缩放 | **3.3 ms/帧 = 300 fps** | — |
| 像素回读校验 | PASS（前 8 采样点与 CPU 重算一致） | — |

> ★ **`libMali.so` 是 ARM 专有二进制，本仓库不随附。** 需自备（同芯片 OpenWrt/QWRT 固件的
> `usr/lib/mali-vulkan-amlogic-g12b-glibc/lib/libMali.so`，或 Amlogic 官方 BSP）。
> 本仓库只提供加载器与验证工具，不分发该二进制。
>
> **Vulkan 仍未打通**：`libMali.so` 导出 `vkCreateInstance`，但 ARM 的 Vulkan ICD 入口
> （`vk_icdGetInstanceProcAddr`）需要额外注册，且 kbase 与 ARM Vulkan 驱动版本的匹配未验证。
> OpenCL 足够覆盖 tonemap / 缩放 / 色彩变换这类计算需求。

---
