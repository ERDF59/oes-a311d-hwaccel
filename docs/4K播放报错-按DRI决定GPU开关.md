# 4K H.265 播放报错：gpu.enable 必须按 /dev/dri 能力决定

> 2026-12-16 真机事故与修复。涉及机型：OES（A311D，内核 6.18.18.c1278-trim，
> 厂商 `mali_kbase` 栈，无 `/dev/dri`）。

## 现象

网页版飞牛影视播放 4K H.265 片（如「西游记动画版 2160p H.265」）报「播放出错」，
mediasrv.log：

```
12-16 09:02:04 [error] /dev/dri not existed
12-16 09:17:36 [info]  G12B pipeline: V4L2 DRM PRIME decode -> Mali Vulkan scale -> HCODEC libamvenc264
12-16 09:17:46 [error] [ffmpeg] errno -22, msg 'Invalid argument'
12-16 09:17:46 [error] [mediasrv_c2e] abort, src file '...2160p.H.265.mp4'
```

## 根因

飞牛 mediasrv 对 4K H.265 会选**原生 G12B 全硬链**：

```
V4L2 DRM PRIME decode -> Mali Vulkan scale -> HCODEC libamvenc264
```

这条链强制依赖 `/dev/dri/renderD128`（DRM PRIME + Vulkan 缩放）。而本机：

- 内核 c1278 用厂商 `mali_kbase`，只有 `/dev/mali0`，**不提供 `/dev/dri`**
- 设备上没有、也编不出 c1278 的 `panfrost.ko`（现成的 ko 都是 c1151/c1191，vermagic 不匹配；
  headers 是精简版，无 DRM 源码）
- 之前 `gpu.enable=true` 时，mediasrv 仍尝试这条链 → 每次 `errno -22`

关键点：**1080p 和软解回退路径没问题**（走 `v4l2 m2m` + 硬编），只有 4K H.265 会被
mediasrv 拽到那条要 DRM 的原生链上。

## 修复

`gpu.enable` 不再无条件写 `true`，改成**按 `/dev/dri` 能力决定**：

| 条件 | gpu.enable | 影视转码路径 |
|---|---|---|
| `/dev/dri/renderD128` 存在（C 方案/panfrost 在位） | `true` | 原生 G12B 硬解+缩放+硬编 |
| 不存在（厂商 mali_kbase 栈，本机情况） | `false` | 软解 + 硬编（`oes_swdec_fallback.so` + `oes_hwenc_redirect.so`） |

涉及三处，口径一致：

1. `cmd/install_callback` 4.8 节：安装时按 `/dev/dri` 决定 gpu.enable
2. `cmd/install_callback` 4.85 节：安装收尾自愈按 `/dev/dri` 决定
3. `cmd/install_callback` 里的 `oes-boot-guard.sh`：开机自愈按 `/dev/dri` 决定

## 验证（2026-12-16 09:38 实测）

手工把 `mediasrv.conf` 的 `gpu.enable` 改 `false` 并重启 mediasrv 后，
再播同一部 4K 西游记：

```
09:38:18 [info] gpu enable: false, selected sequence list: [1]
（之后无任何 errno -22 / abort / G12B pipeline）
```

播放正常，走软解+硬编，CPU 占用高一些但 4K 可播。

## 排障命令

```bash
# 当前 GPU 开关
cat /usr/trim/etc/mediasrv.conf | grep -o '"enable":[a-z]*'

# 有没有 DRM 节点
ls /dev/dri/ 2>/dev/null || echo "无 /dev/dri（影视须走软解）"

# 播 4K 后看是否还报 -22
tail -30 /usr/trim/logs/mediasrv.log | grep -E 'errno|abort|G12B pipeline'
```

## 补充说明

- 若将来给这台机器装上 c1278 的 panfrost（`/dev/dri/renderD128` 出现），
  开机守卫会在下次重启自动把 `gpu.enable` 改回 `true`，原生 4K 硬链恢复，无需手工改。
- 软解+硬编不影响 1080p/10bit 片的既有能力；HEVC 8bit 硬编仍受「让路租约」边界限制
  （见 README）。
