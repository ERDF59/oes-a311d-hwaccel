/*
 * oes_hwdec_inject.so v27 - 伪装真身 V4L2 M2M 硬解器为软解（过 mediasrv filter graph）
 *                        + avformat_open_input hook（取片长，全硬解模式）
 *                        + B-frame 检测 + 智能降级（v27）
 *
 * v27：Amlogic v4l2m2m H264 解码器不支持 B 帧（amvdec_mh264_v4l 驱动级上限）。
 *   send_packet 里解析 H.264 NAL（slice_type via Exp-Golomb），一旦检测到 B 帧
 *   就关闭本进程的硬解注入（g_on=0）→ mediasrv 下一帧起自动回退软解；
 *   硬编由 oes_hwenc_redirect.so 始终走 vencd，不受影响。
 *   ⇒ 无 B 帧流「硬解+硬编」，有 B 帧流「软解+硬编」，长片不再撞 worker 40s 超时。
 *   默认开启（OES_HWDEC_INJECT 不设=开；=0 仅作应急强制关）。
 *
 * 核心机制（v15 已验证）：
 *  - find_decoder 返回【真身 v4l2m2m AVCodec 结构的字节拷贝】(192B)，
 *    但把 name 改成软解名(h264/hevc)、caps 清掉 HARDWARE/HYBRID/AVOID_PROBING 位。
 *    ⇒ mediasrv 认为它是软解器，走 CPU 帧路径（不触发 GPU/DRM 死锁），
 *      但所有函数指针都是真身 v4l2m2m 的 ⇒ 真正硬件解码，ABI 100% 兼容。
 *  - send_packet: AVCC(4字节长度) → AnnexB(00 00 00 01)，v4l2m2m 才能捞到 SPS/PPS
 *  - receive_frame: wrapper byte@64 清零、补时间戳、NV21→NV12（v17 起在 CPU 副本上做，
 *    帧 memcpy 出 VPU DMA 池——突破编码器 REQBUFS 死锁的关键）
 *
 * v16 新增：hook avformat_open_input（★真实签名 AVFormatContext** ps 在前，
 * 早期 3 参数写法会污染调用导致 worker 全崩——铁血教训），读容器头时长留档。
 *
 * LD_PRELOAD：本 so 放最前；avfix 必须从链中移除（避免双 open2 hook 冲突）。
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdarg.h>

static int g_debug = -1, g_on = -1;
/* v16 全硬解模式：默认常开（短片长片一律硬解，突破 40s 超时靠超时 patch）；
 * OES_HWDEC_INJECT=0 仅作应急强制关 */
static void load_cfg(void)
{
    if (g_on < 0) {
        const char *e = getenv("OES_HWDEC_INJECT");
        g_on = (e && !strcmp(e, "0")) ? 0 : 1;
    }
    if (g_debug < 0) {
        const char *e = getenv("OES_HWDEC_INJECT_DEBUG");
        g_debug = (e && !strcmp(e, "1")) ? 1 : 0;
    }
}
static void ilog(const char *fmt, ...)
{
    int fd = open("/var/log/oes-hwdec-inject.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    char buf[512]; int n;
    if (fd < 0) return;
    va_list ap; va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    if (n > 0) { if (n > (int)sizeof(buf)) n = sizeof(buf); write(fd, buf, n); }
    close(fd);
}
#define L(fmt, ...) do { if (g_debug) ilog("[hwdec-inj] " fmt "\n", ##__VA_ARGS__); } while (0)

typedef const void *(*fn_find_decoder)(int);
typedef const void *(*fn_find_by_name)(const char *);
typedef int (*fn_send_pkt)(void *, const void *);
typedef int (*fn_recv_frame)(void *, void *);
typedef const void *(*fn_desc)(int);
typedef int (*fn_open2)(void *, const void *, void *);
/* ★真实签名：第一个参数是 AVFormatContext** */
typedef int (*fn_open_input)(void **, const char *, void *, void **);

#define ID_H264 27
#define ID_HEVC 173

/* AVCodec 结构（真身 v4l2m2m 拷贝用） */
#define CODEC_NAME(c)  (*(const char *const *)(c))
#define OFF_CAPS       24
#define CAP_HARDWARE      (1 << 18)
#define CAP_HYBRID        (1 << 19)
#define CAP_AVOID_PROBING (1 << 17)
#define PROXY_SZ 192

/* AVFrame 布局（mediasrv 私有 libavutil60，v31 实测验证过出真帧） */
#define AV8_OFF_DATA0 0
#define AV8_OFF_LS0   64
#define AV8_OFF_WIDTH 104
#define AV8_OFF_HEIGHT 108
#define AV8_OFF_FORMAT 116
#define AV8_OFF_PTS   136
#define AV8_OFF_PKT_DTS 144
#define AV8_OFF_BEST 304
#define INT64_MIN_VAL 0x8000000000000000ULL

static fn_find_decoder real_find;
static fn_find_by_name real_byname;
static fn_send_pkt real_send_pkt;
static fn_recv_frame real_recv_frame;
static fn_desc real_desc;
static fn_open2 real_open2;
static fn_open_input real_open_input;
static unsigned long g_sp_n, g_rf_ok, g_open2_n, g_enc_open;   /* 取证计数 */

/* 代理 ctx 登记（只对用代理解码器的 ctx 做 AVCC→AnnexB / 帧后处理，
   避免破坏 rkmpp 探测流和音频流） */
#define MAX_CTX 32
static void *g_vctx[MAX_CTX];
static int g_vctx_n;
static void ctx_add(void *c)
{
    int i;
    if (!c) return;
    for (i = 0; i < g_vctx_n; i++) if (g_vctx[i] == c) return;
    if (g_vctx_n < MAX_CTX) g_vctx[g_vctx_n++] = c;
}
static int is_proxy_ctx(void *c)
{
    int i;
    for (i = 0; i < g_vctx_n; i++) if (g_vctx[i] == c) return 1;
    return 0;
}

/* 两个解码槽：0=HEVC, 1=H264。每个槽存伪装后的真身拷贝 */
static unsigned char g_proxy[2][PROXY_SZ] __attribute__((aligned(16)));
static const void *g_real_hw[2];    /* 真身 v4l2m2m codec */
static const void *g_real_sw[2];    /* 真身纯软解 codec（给第二个 ctx 用） */
static const char *g_swname[2];     /* 软解名 */
static int g_ready[2];
static int g_used[2];               /* 已注入次数（只注入第一个 ctx） */
static void *g_video_ctx = NULL;    /* 主视频解码 ctx（收到大包的那个） */
static int slot_of(int id) { return id == ID_HEVC ? 0 : (id == ID_H264 ? 1 : -1); }

/* 构造伪装 codec：真身 v4l2m2m 字节拷贝 + name软解化 + caps清硬件位 */
static void proxy_build(int s)
{
    int caps, orig;
    const void *src = g_real_hw[s];
    if (!src) return;
    memset(g_proxy[s], 0, PROXY_SZ);
    memcpy(g_proxy[s], src, PROXY_SZ);
    *(const char **)g_proxy[s] = g_swname[s];
    orig = *(const int *)((const char *)src + OFF_CAPS);
    caps = orig & ~(CAP_HARDWARE | CAP_HYBRID | CAP_AVOID_PROBING);
    memcpy(g_proxy[s] + OFF_CAPS, &caps, sizeof(int));
    g_ready[s] = 1;
    L("proxy[%d] 真身=%s name->%s caps=0x%x->0x%x",
      s, CODEC_NAME(src), g_swname[s], orig, caps);
}

static void ensure_codecs(int s, int id)
{
    if (!real_find) real_find = (fn_find_decoder)dlsym(RTLD_NEXT, "avcodec_find_decoder");
    if (!real_byname) real_byname = (fn_find_by_name)dlsym(RTLD_NEXT, "avcodec_find_decoder_by_name");
    if (!g_ready[s]) {
        if (!g_real_sw[s] && real_find)
            g_real_sw[s] = real_find(id);   /* 真身软解（native h264/hevc） */
        if (!g_real_hw[s] && real_byname)
            g_real_hw[s] = real_byname(id == ID_HEVC ? "hevc_v4l2m2m" : "h264_v4l2m2m");
        if (g_real_hw[s]) {
            g_swname[s] = (id == ID_HEVC) ? "hevc" : "h264";
            proxy_build(s);
        }
    }
}

/* 时间戳 FIFO */
#define FIFO_N 1024
static int64_t g_fifo_pts[FIFO_N], g_fifo_dts[FIFO_N];
static int g_fifo_head, g_fifo_tail, g_fifo_n;
static void fifo_push(int64_t pts, int64_t dts)
{
    if (g_fifo_n >= FIFO_N) { g_fifo_head = (g_fifo_head + 1) % FIFO_N; g_fifo_n--; }
    g_fifo_pts[g_fifo_tail] = pts; g_fifo_dts[g_fifo_tail] = dts;
    g_fifo_tail = (g_fifo_tail + 1) % FIFO_N; g_fifo_n++;
}
static int fifo_pop(int64_t *pts, int64_t *dts)
{
    if (g_fifo_n <= 0) return 0;
    *pts = g_fifo_pts[g_fifo_head]; *dts = g_fifo_dts[g_fifo_head];
    g_fifo_head = (g_fifo_head + 1) % FIFO_N; g_fifo_n--;
    return 1;
}

/* ===== v16 全自动：按片长自动开关 =====
 * hook avformat_open_input 拿到本地文件路径 → 解析容器头读时长（MP4/MOV 的 mvhd）→
 * 短片(≤阈值)自动硬解、长片自动软解。拿不到时长/非本地文件 → 保持当前态（保守软解）。 */
#define DUR_THRESH_SEC 35          /* 预热 >40s 撞 worker 超时，35s 留余量 */
static int g_dur_secs = -1;         /* -1=未知 */
static int g_dur_known = 0;

static int64_t be32(const unsigned char *b)
{
    return (int64_t)(((uint32_t)b[0]<<24)|((uint32_t)b[1]<<16)|((uint32_t)b[2]<<8)|(uint32_t)b[3]);
}

/* MP4/MOV：顺序扫 box 找 mvhd（免全量解析，容器头足够小） */
static int probe_mp4_duration(const char *path)
{
    FILE *f = fopen(path, "rb");
    unsigned char hdr[16], vb[40];
    int64_t pos;
    if (!f) return -1;
    if (fread(hdr, 1, 16, f) != 16) { fclose(f); return -1; }
    if (memcmp(hdr + 4, "ftyp", 4) != 0) { fclose(f); return -1; }
    pos = 16;
    for (;;) {
        unsigned char bh[8];
        if (fseek(f, (long)pos, SEEK_SET) != 0) break;
        if (fread(bh, 1, 8, f) != 8) break;
        int64_t len = be32(bh);
        if (len < 8 || len > (int64_t)200 << 20) break;
        if (!memcmp(bh + 4, "mvhd", 4)) {
            int ver;
            int64_t timescale = 0, dur = 0;
            if (fseek(f, (long)(pos + 8 + 4), SEEK_SET) != 0) break;   /* 跳 box 头+ver/flags */
            if (fread(vb, 1, 1, f) != 1) break;
            ver = vb[0];
            if (ver == 1) {
                unsigned char ts[16];
                if (fseek(f, (long)(pos + 8 + 4 + 16), SEEK_SET) != 0) break;
                if (fread(ts, 1, 12, f) != 12) break;                   /* timescale(4)+duration(8) */
                timescale = be32(ts);
                dur = ((uint64_t)ts[4]<<56)|((uint64_t)ts[5]<<48)|((uint64_t)ts[6]<<40)|
                      ((uint64_t)ts[7]<<32)|((uint64_t)ts[8]<<24)|((uint64_t)ts[9]<<16)|
                      ((uint64_t)ts[10]<<8)|(uint64_t)ts[11];
            } else {
                unsigned char ts[16];
                if (fseek(f, (long)(pos + 8 + 4 + 8), SEEK_SET) != 0) break;
                if (fread(ts, 1, 8, f) != 8) break;                    /* timescale(4)+duration(4) */
                timescale = be32(ts);
                dur = be32(ts + 4);
            }
            fclose(f);
            if (timescale > 0 && dur > 0 && dur < (int64_t)86400 * timescale)
                return (int)(dur / timescale);
            return -1;
        }
        pos += len;
    }
    fclose(f);
    return -1;
}

/* MKV：EBML 头里 Info/Duration（0x4489 后跟 4 字节 float，粗扫前 1MB） */
static int probe_mkv_duration(const char *path)
{
    FILE *f = fopen(path, "rb");
    unsigned char buf[4096];
    if (!f) return -1;
    for (;;) {
        size_t n = fread(buf, 1, sizeof(buf), f);
        int i;
        if (n < 8) break;
        for (i = 0; i + 8 < (int)n; i++) {
            if (buf[i] == 0x44 && buf[i+1] == 0x89) {        /* Duration element ID */
                float d;
                memcpy(&d, buf + i + 2, 4);
                fclose(f);
                if (d > 0.0f && d < 86400.0f) return (int)d;
                return -1;
            }
        }
        if (ftell(f) > (1 << 20)) break;
    }
    fclose(f);
    return -1;
}

static int probe_duration(const char *path)
{
    int d = -1;
    size_t L;
    if (!path) return -1;
    L = strlen(path);
    if (L > 4 && (!strcmp(path + L - 4, ".mp4") || !strcmp(path + L - 4, ".mov") ||
                  !strcmp(path + L - 4, ".MP4") || !strcmp(path + L - 4, ".M4V") ||
                  !strcmp(path + L - 4, ".mov") || !strcmp(path + L - 4, ".3gp")))
        d = probe_mp4_duration(path);
    else if (L > 4 && (!strcmp(path + L - 4, ".mkv") || !strcmp(path + L - 4, ".webm")))
        d = probe_mkv_duration(path);
    return d;
}

/* v16：hook avformat_open_input（真实签名 AVFormatContext** ps, url, fmt, options）
 * 拿本地文件 url → 解析容器头读时长（仅记录取证；突破超时走 patch 层） */
int avformat_open_input(void **ps, const char *url, void *fmt, void **opts)
{
    int rc;
    if (!real_open_input) real_open_input = (fn_open_input)dlsym(RTLD_NEXT, "avformat_open_input");
    if (url && url[0] == '/' && g_on > 0) {
        int d = probe_duration(url);
        if (d >= 0) {
            g_dur_secs = d; g_dur_known = 1;
            L("OPEN url=%s dur=%ds (全硬解模式)", url, d);
        }
    }
    rc = real_open_input ? real_open_input(ps, url, fmt, opts) : -1;
    return rc;
}

/* ===== 查找阶段：返回伪装代理 ===== */
const void *avcodec_find_decoder(int id)
{
    int s = slot_of(id);
    load_cfg();
    if (!real_find) real_find = (fn_find_decoder)dlsym(RTLD_NEXT, "avcodec_find_decoder");
    if (s < 0 || !g_on) {
        if (g_debug) L("find_decoder PASS id=%d", id);
        return real_find ? real_find(id) : NULL;
    }
    ensure_codecs(s, id);
    if (!g_ready[s]) return real_find ? real_find(id) : NULL;
    /* ★v12：/dev/video26 只支持单个打开实例。mediasrv 会创建多个 H264 ctx
       （主转码 + blank ts 探测），若都注入真身 v4l2m2m，第二个 REQBUFS 失败
       ⇒ 整体 4096。只注入【第一个】ctx，其余回落真软解。 */
    if (g_used[s]) {
        L("find_decoder id=%d -> 真软解（第%d个，跳过注入）", id, g_used[s] + 1);
        g_used[s]++;
        return real_find ? real_find(id) : NULL;
    }
    g_used[s]++;
    L("find_decoder id=%d -> proxy[%d] name=%s", id, s, g_swname[s]);
    return (const void *)g_proxy[s];
}
const void *avcodec_find_decoder_by_name(const char *name)
{
    load_cfg();
    if (!real_byname) real_byname = (fn_find_by_name)dlsym(RTLD_NEXT, "avcodec_find_decoder_by_name");
    /* ★v13：mediasrv 对 "h264"/"hevc" 的按名查找返回平台优选(v4l2m2m/rkmpp)，
       第二个 ctx（blank ts 探测）会用它抢 /dev/video26 ⇒ REQBUFS 失败。
       这里强制返回 native 软解（avcodec_find_decoder(id) 真身），避免抢设备。
       注意：avfix 的 find_sw_decoder 经 RTLD_NEXT 也会走到这里，返回真软解正是它想要的。 */
    if (g_on && name) {
        int id = -1;
        if (!strcmp(name, "h264")) id = ID_H264;
        else if (!strcmp(name, "hevc")) id = ID_HEVC;
        if (id > 0) {
            ensure_codecs(slot_of(id), id);
            if (g_real_sw[slot_of(id)]) {
                const void *c = g_real_sw[slot_of(id)];
                L("find_by_name '%s' -> native软解 %s", name, CODEC_NAME(c));
                return c;
            }
        }
    }
    if (g_debug && name) L("find_by_name PASS '%s'", name);
    return real_byname ? real_byname(name) : NULL;
}

/* ★ open2 hook 已移除：它会干扰 avfix 对 rkmpp 的处理，导致 generate blank ts
   致命失败。ctx 识别改用 send_packet 的 packet 尺寸特征（见下）。 */

/* ===== 像素格式解析（NV21→NV12） ===== */
static int g_nv21_val = -1, g_nv12_val = -1;
static void resolve_pixfmts(void)
{
    int i;
    if (g_nv21_val >= 0) return;
    if (!real_desc) real_desc = (fn_desc)dlsym(RTLD_NEXT, "av_pix_fmt_desc_get");
    if (!real_desc) return;
    for (i = 0; i < 64; i++) {
        const void *d = real_desc(i);
        const char *n = d ? *(const char *const *)d : NULL;
        if (!n) continue;
        if (!strcmp(n, "nv21") && g_nv21_val < 0) g_nv21_val = i;
        if (!strcmp(n, "nv12") && g_nv12_val < 0) g_nv12_val = i;
        if (g_nv21_val >= 0 && g_nv12_val >= 0) return;
    }
}

/* /proc/self/maps 可写检查（保护 AVCC reframe） */
#define MAPS_N 512
static unsigned long g_maps_s[MAPS_N], g_maps_e[MAPS_N];
static char g_maps_perm[MAPS_N][5];
static int g_maps_n, g_maps_done;
static int addr_writable(void *p)
{
    unsigned long a = (unsigned long)p; int i;
    if (!g_maps_done) {
        FILE *f = fopen("/proc/self/maps", "r"); char line[256];
        g_maps_done = 1;
        if (f) {
            while (fgets(line, sizeof(line), f) && g_maps_n < MAPS_N) {
                unsigned long ss, ee; char perms[8];
                if (sscanf(line, "%lx-%lx %4s", &ss, &ee, perms) == 3) {
                    g_maps_s[g_maps_n]=ss; g_maps_e[g_maps_n]=ee;
                    memcpy(g_maps_perm[g_maps_n], perms, 4); g_maps_perm[g_maps_n][4]=0;
                    g_maps_n++;
                }
            }
            fclose(f);
        }
    }
    for (i=0;i<g_maps_n;i++)
        if (a>=g_maps_s[i] && a<g_maps_e[i])
            return g_maps_perm[i][0]=='r' && g_maps_perm[i][1]=='w';
    return 1;
}

/* v22：ioctl hook——mediasrv 每段重新 REQBUFS 编码器，v4l2m2m 队列已存在返回 EAGAIN。
   对编码器 fd 的 REQBUFS 先 STREAMOFF + REQBUFS(count=0) 释放旧队列再透传。 */
#include <sys/ioctl.h>
#include <stdarg.h>
#include <fcntl.h>
#define VREQBUFS   0xC0145608UL
#define VSTREAMOFF 0x40045613UL
typedef int (*fn_ioctl)(int, unsigned long, void *);
typedef int (*fn_open3)(const char *, int, ...);
static fn_ioctl real_ioctl;
static fn_open3 real_open3;
static int g_enc_fd = -1, g_enc_opened;
static unsigned long g_reqbufs_n, g_open_n;

int open(const char *path, int flags, ...)
{
    int fd;
    unsigned int mode = 0;
    if (flags & O_CREAT) {
        va_list ap; va_start(ap, flags);
        mode = va_arg(ap, unsigned int);
        va_end(ap);
    }
    if (!real_open3) real_open3 = (fn_open3)dlsym(RTLD_NEXT, "open");
    fd = real_open3(path, flags, mode);
    if (g_open_n < 5) L("OPEN-CALLED#%lu path=%s fd=%d", g_open_n++, path ? path : "(null)", fd);
    if (fd >= 0 && path && strstr(path, "amvenc_avc") && !g_enc_opened) {
        g_enc_fd = fd; g_enc_opened = 1;
        L("OPEN-ENC fd=%d path=%s", fd, path);
    }
    return fd;
}

int ioctl(int fd, unsigned long req, ...)
{
    long rc;
    void *arg;
    va_list ap; va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);
    if (!real_ioctl) real_ioctl = (fn_ioctl)dlsym(RTLD_NEXT, "ioctl");
    if (!real_ioctl) return -1;
    if (fd == g_enc_fd && req == VREQBUFS && arg) {
        g_reqbufs_n++;
        if (g_reqbufs_n <= 3 || (g_reqbufs_n % 100) == 0)
            L("ENC-REQBUFS#%lu fd=%d (先释放旧队列)", g_reqbufs_n, fd);
        real_ioctl(fd, VSTREAMOFF, (void *)1);
        { unsigned char z[20]; memset(z, 0, sizeof(z));
          *(unsigned int *)z = 0;                 /* count=0 释放队列 */
          *(unsigned int *)(z + 4) = 1;          /* type=VIDEO_CAPTURE */
          real_ioctl(fd, VREQBUFS, z); }
    }
    rc = real_ioctl(fd, req, arg);
    return rc;
}

/* v21：open2 hook——解码 ctx（代理 codec）塞 num_capture_buffers=4 */
typedef int (*fn_dict_set)(void **, const char *, const char *, int);
static fn_dict_set real_dict_set;

int avcodec_open2(void *avctx, const void *codec, void *opts)
{
    int rc;
    if (!real_open2) real_open2 = (fn_open2)dlsym(RTLD_NEXT, "avcodec_open2");
    if (!real_open2) return -1;
    if (codec == g_proxy[0] || codec == g_proxy[1]) {
        if (!real_dict_set) real_dict_set = (fn_dict_set)dlsym(RTLD_NEXT, "av_dict_set");
        if (real_dict_set) {
            void *dict = NULL;
            real_dict_set(&dict, "num_capture_buffers", "2", 0);
            real_dict_set(&dict, "num_output_buffers", "2", 0);
            L("OPEN2-DECODE codec=%p -> cap=2 out=2", codec);
            rc = real_open2(avctx, codec, &dict);
            if (rc >= 0) ctx_add(avctx);
            return rc;
        }
    }
    /* v21.1 取证：编码器 open2 计数（h264_v4l2m2m 真身） */
    { const char *cn = codec ? *(const char *const *)codec : NULL;
      if (cn && !strcmp(cn, "h264_v4l2m2m")) {
          g_enc_open++;
          if (g_enc_open <= 6) L("ENC-OPEN#%lu ctx=%p", g_enc_open, avctx);
      }
    }
    rc = real_open2(avctx, codec, opts);
    return rc;
}

/* ===== v27: B-frame 剥离 =====
 * v4l2m2m H264 解码器不支持 B-frame（有 B-frame 的流只出 2 帧就停）。
 * 解析 AVCC NAL 单元，移除 B-frame slice，只送 I/P 帧给硬解器。
 * slice_type: 0=P, 1=B, 2=I, 3=SP, 4=SI, 5=PS, 6=BS */

static int read_ue_golomb(const unsigned char *data, int data_len, int *bit_pos)
{
    int leading_zeros = 0;
    while (*bit_pos < data_len * 8) {
        int byte_idx = *bit_pos >> 3;
        int bit_idx = 7 - (*bit_pos & 7);
        if ((data[byte_idx] >> bit_idx) & 1) break;
        leading_zeros++;
        (*bit_pos)++;
        if (leading_zeros > 16) return -1;
    }
    if (*bit_pos >= data_len * 8) return -1;
    (*bit_pos)++;
    /* code = (1 << leading_zeros) - 1 + suffix */
    unsigned int suffix = 0;
    for (int i = 0; i < (int)leading_zeros; i++) {
        if (*bit_pos >= data_len * 8) return -1;
        int byte_idx = *bit_pos >> 3;
        int bit_idx = 7 - (*bit_pos & 7);
        suffix = (suffix << 1) | ((data[byte_idx] >> bit_idx) & 1);
        (*bit_pos)++;
    }
    return (int)((1u << leading_zeros) - 1 + suffix);
}

/* 检查 NAL 单元是否为 B-frame slice。返回 1=B, 0=非B, -1=错误 */
static int is_bframe_nal(const unsigned char *nal_data, int nal_len)
{
    if (nal_len < 3) return 0;
    int nal_type = nal_data[0] & 0x1F;
    if (nal_type != 1 && nal_type != 5) return 0;  /* 非 slice */
    /* slice header 从 byte 1 开始（NAL header=1 byte） */
    int bit_pos = 8;
    /* first_mb_in_slice (ue) */
    if (read_ue_golomb(nal_data, nal_len, &bit_pos) < 0) return -1;
    /* slice_type (ue) */
    int st = read_ue_golomb(nal_data, nal_len, &bit_pos);
    if (st < 0) return -1;
    if (g_sp_n <= 8)
        L("NAL-DEBUG sp_n=%lu type=%d slice_type=%d nal_ref_idc=%d nal[0]=0x%02x nal[1]=0x%02x nal[2]=0x%02x nal_len=%d",
          g_sp_n, nal_type, st, (nal_data[0] >> 5) & 0x3,
          nal_data[0], nal_data[1], nal_data[2], nal_len);
    /* slice_type: 0=P, 1=B, 2=I, 3=SP, 4=SI, 5=PS, 6=BS */
    return (st == 1 || st == 6) ? 1 : 0;
}

/* 从 AVCC 包中剥离 B-frame NAL 单元。原地修改 d 和 sz。
 * 返回移除的 B-frame 数量，-1=错误，0=无 B-frame */
static int strip_bframes(unsigned char *d, int *sz)
{
    int pos = 0, write_pos = 0, bframe_count = 0;
    int orig_sz = *sz;
    int nal_count = 0;
    while (pos + 4 <= *sz) {
        unsigned nal_len = ((unsigned)d[pos]<<24)|((unsigned)d[pos+1]<<16)
                         |((unsigned)d[pos+2]<<8)|(unsigned)d[pos+3];
        if (nal_len < 1 || pos + 4 + (int)nal_len > *sz) break;
        nal_count++;
        if (is_bframe_nal(d + pos + 4, (int)nal_len) == 1) {
            bframe_count++;
            pos += 4 + (int)nal_len;
            continue;
        }
        /* 非 B-frame：拷贝到 write_pos */
        if (write_pos != pos) {
            memmove(d + write_pos, d + pos, 4 + (int)nal_len);
        }
        write_pos += 4 + (int)nal_len;
        pos += 4 + (int)nal_len;
    }
    if (g_sp_n <= 8)
        L("STRIP-DEBUG sp_n=%lu orig_sz=%d nals=%d bframes=%d write_pos=%d",
          g_sp_n, orig_sz, nal_count, bframe_count, write_pos);
    if (bframe_count > 0) {
        *sz = write_pos;
        if (g_sp_n <= 6 || (g_sp_n % 500) == 0)
            L("STRIP-BFRAME ctx=%p orig=%d stripped=%d bframes=%d",
              g_video_ctx, orig_sz, write_pos, bframe_count);
    }
    return bframe_count;
}

/* ===== send_packet: B-frame 检测 + 智能降级 ===== */
static unsigned long g_sp_n;
static int g_bframe_detected = 0;
int avcodec_send_packet(void *ctx, const void *pkt)
{
    int rc;
    if (!real_send_pkt) real_send_pkt = (fn_send_pkt)dlsym(RTLD_NEXT, "avcodec_send_packet");
    if (!real_send_pkt) return -1;
    g_sp_n++;
    if (!pkt) L("EOS-CALLED ctx=%p sp_n=%lu rf_ok=%lu (mediasrv 发刷新包了吗)", ctx, g_sp_n, g_rf_ok);
    /* v27 智能降级：检测到 B-frame 后禁用 HW 解码注入，降级到软解+硬编 */
    if (g_on && pkt) {
        unsigned char *d = NULL; int sz = 0;
        memcpy(&d, (char *)pkt + 24, sizeof(d));
        memcpy(&sz, (char *)pkt + 32, 4);
        if (g_sp_n <= 8 || (g_sp_n % 500) == 0)
            L("SP#%lu ctx=%p sz=%d", g_sp_n, ctx, sz);
        /* 检测 B-frame：一旦检测到就禁用 HW 解码注入 */
        if (sz > 100 && d && addr_writable(d) && !g_bframe_detected) {
            if (!g_video_ctx) g_video_ctx = ctx;
            int nb = strip_bframes(d, &sz);
            if (nb > 0) {
                L("BFRAME-DETECTED sp_n=%lu -> 降级到软解+硬编", g_sp_n);
                g_bframe_detected = 1;
                g_on = 0;  /* 禁用 HW 解码注入，mediasrv 自动用软解 */
                return real_send_pkt(ctx, pkt);  /* 发送原始包（带 B-frame）给软解 */
            }
        }
        /* 无 B-frame：正常 HW 解码路径 */
        if (sz > 100 && d && addr_writable(d)) {
            int nb = strip_bframes(d, &sz);
            if (sz == 0) {
                if (g_sp_n <= 8)
                    L("SKIP-EMPTY-PKT sp_n=%lu (all B-frames stripped)", g_sp_n);
                return 0;
            }
            memcpy((char *)pkt + 32, &sz, 4);
        }
        { int64_t ppts, pdts;
          memcpy(&ppts, (char *)pkt + 8, 8); memcpy(&pdts, (char *)pkt + 16, 8);
          if (ctx == g_video_ctx || !g_video_ctx) fifo_push(ppts, pdts); }
    }
    rc = real_send_pkt(ctx, pkt);
    return rc;
}

/* ===== receive_frame: 代理硬解帧 CPU 化 ===== */
static unsigned long g_rf, g_wfix, g_nvconv, g_ptsfix, g_rr_n;

/* v17 突破：帧 memcpy 到 CPU 内存（freelist 池），释放 VPU DMA 池给编码器。
   mediasrv filter graph 同步 scale（拿帧→scale→unref），16 槽足够周转。 */
#define CPUBUF_N 16
static void *g_cpbuf[CPUBUF_N];
static long g_cpbuf_sz[CPUBUF_N];
static int g_cpbuf_w[CPUBUF_N], g_cpbuf_h[CPUBUF_N];
static unsigned long g_cpbuf_age[CPUBUF_N];
static unsigned long g_cp_age;
static unsigned long g_cp_wait, g_cp_force;
static void *cpbuf_get(int w, int h, long ySize, long uvSize)
{
    int i, best = -1; long bestAge = 0;
    for (i = 0; i < CPUBUF_N; i++) {
        if (g_cpbuf[i] && g_cpbuf_w[i] == w && g_cpbuf_h[i] == h) {
            g_cpbuf_age[i] = ++g_cp_age; return g_cpbuf[i];   /* 尺寸匹配即复用 */
        }
        if (g_cpbuf[i] && g_cpbuf_age[i] > bestAge) { bestAge = g_cpbuf_age[i]; best = i; }
    }
    /* 无匹配槽：等 100ms 让 mediasrv 释放帧；超时强制覆盖最旧 */
    { int spin; for (spin = 0; spin < 100; spin++) {
        usleep(1000);
        for (i = 0; i < CPUBUF_N; i++)
            if (g_cpbuf[i] && g_cpbuf_w[i] == w && g_cpbuf_h[i] == h) {
                g_cpbuf_age[i] = ++g_cp_age; return g_cpbuf[i];
            }
    } }
    if (best < 0) return NULL;      /* 全空：懒分配 */
    if (g_cpbuf[best] && g_cpbuf_sz[best] < ySize + uvSize) {
        free(g_cpbuf[best]);
        g_cpbuf[best] = NULL;
    }
    if (!g_cpbuf[best]) {
        g_cpbuf[best] = malloc(ySize + uvSize);
        g_cpbuf_sz[best] = ySize + uvSize;
    }
    g_cpbuf_w[best] = w; g_cpbuf_h[best] = h;
    g_cpbuf_age[best] = ++g_cp_age;
    if (g_cp_wait < 2) g_cp_wait++;
    return g_cpbuf[best];
}

int avcodec_receive_frame(void *ctx, void *frame)
{
    int rc;
    if (!real_recv_frame) real_recv_frame = (fn_recv_frame)dlsym(RTLD_NEXT, "avcodec_receive_frame");
    if (!real_recv_frame) return -1;
    rc = real_recv_frame(ctx, frame);
    g_rf++;
    g_rr_n++;
    if (rc >= 0) g_rf_ok++;
    if (g_rr_n <= 12 || (g_rr_n % 500) == 0)
        L("RR#%lu ctx=%p rc=%d frame=%p ok=%lu", g_rr_n, ctx, rc, frame, g_rf_ok);
    if (rc >= 0 && frame && g_on && ctx == g_video_ctx) {
        int fmt = *(int *)((char *)frame + AV8_OFF_FORMAT);
        int64_t best = *(int64_t *)((char *)frame + AV8_OFF_BEST);
        int64_t pts = *(int64_t *)((char *)frame + AV8_OFF_PTS);
        int w = *(int *)((char *)frame + AV8_OFF_WIDTH);
        int h = *(int *)((char *)frame + AV8_OFF_HEIGHT);
        resolve_pixfmts();
        if (w > 0 && h > 0 && (g_rf <= 8 || (g_rf % 100) == 0))
            L("FRAME ctx=%p rc=%d fmt=%d %dx%d wfix=%lu nv=%lu pts=%lu",
              ctx, rc, fmt, w, h, g_wfix, g_nvconv, g_ptsfix);

        /* ① wrapper.byte@64 清零 */
        { unsigned char *wp = (unsigned char *)frame - 32;
          if (wp[64]) { wp[64] = 0; g_wfix++; } }
        /* ② 补时间戳 */
        if (best == (int64_t)INT64_MIN_VAL || pts == (int64_t)INT64_MIN_VAL) {
            int64_t fpts, fdts;
            if (fifo_pop(&fpts, &fdts) && fpts != (int64_t)INT64_MIN_VAL) {
                memcpy((char *)frame + AV8_OFF_BEST, &fpts, 8);
                memcpy((char *)frame + AV8_OFF_PTS, &fpts, 8);
                if (fdts != (int64_t)INT64_MIN_VAL)
                    memcpy((char *)frame + AV8_OFF_PKT_DTS, &fdts, 8);
                g_ptsfix++;
            }
        }
        /* ③ v18：帧 memcpy 到 CPU 缓冲（释放 VPU 池），chroma 转换在 CPU 副本上做 */
        if (w > 0 && h > 0 && g_on && ctx == g_video_ctx) {
            unsigned char *d0 = *(unsigned char **)((char *)frame + AV8_OFF_DATA0);
            unsigned char *d1 = *(unsigned char **)((char *)frame + AV8_OFF_DATA0 + 8);
            unsigned char *d2 = *(unsigned char **)((char *)frame + AV8_OFF_DATA0 + 16);
            int ls0 = *(int *)((char *)frame + AV8_OFF_LS0);
            int ls1 = *(int *)((char *)frame + AV8_OFF_LS0 + 4);
            int ls2 = *(int *)((char *)frame + AV8_OFF_LS0 + 8);
            long ySize = (long)ls0 * h;
            long uSize = (ls1 > 0) ? (long)ls1 * (h / 2) : 0;
            long vSize = (ls2 > 0) ? (long)ls2 * (h / 2) : 0;
            int planes = (d2 && ls2 > 0) ? 3 : ((d1 && ls1 > 0) ? 2 : 1);
            if (d0 && cpbuf_get(w, h, ySize + uSize + vSize, 0)) {
                int i; void *cpu = NULL;
                for (i = 0; i < CPUBUF_N; i++)
                    if (g_cpbuf[i] && g_cpbuf_w[i] == w && g_cpbuf_h[i] == h
                        && g_cpbuf_age[i] == g_cp_age) { cpu = g_cpbuf[i]; break; }
                if (cpu) {
                    memcpy(cpu, d0, ySize);
                    if (planes >= 2 && d1) memcpy((char *)cpu + ySize, d1, uSize);
                    if (planes >= 3 && d2) memcpy((char *)cpu + ySize + uSize, d2, vSize);
                    /* NV21/NV12 半字节交换（U/V 交织时 data[1] 指向交织平面） */
                    if (fmt == g_nv21_val && planes == 2 && d1) {
                        int k; for (k = 0; k < uSize; k += 2) {
                            unsigned char t = ((unsigned char *)cpu)[ySize + k];
                            ((unsigned char *)cpu)[ySize + k] = ((unsigned char *)cpu)[ySize + k + 1];
                            ((unsigned char *)cpu)[ySize + k + 1] = t; }
                        *(int *)((char *)frame + AV8_OFF_FORMAT) = g_nv12_val;
                    }
                    memcpy((char *)frame + AV8_OFF_DATA0, &cpu, sizeof(cpu));
                    if (planes == 1) *(unsigned char **)((char *)frame + AV8_OFF_DATA0 + 8) = NULL;
                    else if (planes == 2) {
                        unsigned char *p2 = (unsigned char *)cpu + ySize;
                        memcpy((char *)frame + AV8_OFF_DATA0 + 8, &p2, sizeof(p2));
                        *(unsigned char **)((char *)frame + AV8_OFF_DATA0 + 16) = NULL;
                    } else {
                        unsigned char *p2 = (unsigned char *)cpu + ySize;
                        unsigned char *p3 = (unsigned char *)cpu + ySize + uSize;
                        memcpy((char *)frame + AV8_OFF_DATA0 + 8, &p2, sizeof(p2));
                        memcpy((char *)frame + AV8_OFF_DATA0 + 16, &p3, sizeof(p3));
                    }
                    g_nvconv++;
                }
            }
            /* v18 取证：dump buf 候选偏移的指针（找 v4l2 DMA 映射） */
            if (g_rf <= 3) {
                unsigned long p64 = *(unsigned long *)((char *)frame + 64);
                unsigned long p96 = *(unsigned long *)((char *)frame + 96);
                unsigned long p104 = *(unsigned long *)((char *)frame + 104);
                L("BUFDUMP ctx=%p data=%p fmt=%d planes=%d p64=%p p96=%p p104=%p",
                  ctx, d0, fmt, planes, (void*)p64, (void*)p96, (void*)p104);
            }
        }
    }
    return rc;
}
