#include "download.h"
#include "store.h"
#include "config.h"

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <time.h>
#include <ctype.h>

#include <orbis/Net.h>
#include <orbis/Http.h>
#include <orbis/Ssl.h>
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>
#include <polarssl/sha256.h>

// 并发分片路数：真机已验证双连接模型；更多连接未上机实测，先固定 config.h 配置值。
#define LANE_COUNT     DL_LANE_COUNT
#define LANE_POOLSIZE  (1024 * 1024)
#define LANE_SSLSIZE   (256 * 1024)
#define LANE_HTTPSIZE  (1024 * 1024)
// 独立上下文（探测/单连接/安装提交）规格，与 lane 对齐。
#define HCTX_POOLSIZE  (1024 * 1024)
#define HCTX_SSLSIZE   (256 * 1024)
#define HCTX_HTTPSIZE  (1024 * 1024)
#define DL_BUF         (64 * 1024)
#define HASH_BUF       (128 * 1024)
#define WORKER_STACK   (1024UL * 1024UL)

#define TIMEOUT_CONNECT (5UL * 1000UL * 1000UL)
#define TIMEOUT_RESOLVE (5UL * 1000UL * 1000UL)
#define TIMEOUT_SEND    (10UL * 1000UL * 1000UL)
#define TIMEOUT_RECV    (30UL * 1000UL * 1000UL)

// ---- 全局下载限速（令牌桶；0=不限速）----
// 跨两路线程共享，锁内补充/扣减令牌；等待时长释放锁，避免长时间阻塞另一路。
static OrbisPthreadMutex g_rate_mtx;
// 日志互斥锁：8 个分片线程并发写同一日志，串行化避免行交错串号。
static OrbisPthreadMutex g_log_mtx;
static long long  g_rate_bps  = 0;        // 字节/秒，0 不限
static uint64_t   g_rate_tok  = 0;       // 当前可用令牌（字节）
static uint64_t   g_rate_last = 0;       // 上次补充时间（微秒）
static uint64_t   g_rate_wait_n  = 0;    // 诊断：累计被节流等待次数
static uint64_t   g_rate_wait_us = 0;     // 诊断：累计被节流等待微秒

static void throttle_init(void)
{
    scePthreadMutexInit(&g_rate_mtx, NULL, "ratemtx");
}

void dl_set_rate_limit(long long bps)
{
    if (bps < 0) bps = 0;
    scePthreadMutexLock(&g_rate_mtx);
    g_rate_bps  = bps;
    g_rate_tok  = 0;
    g_rate_last = sceKernelGetProcessTime();
    g_rate_wait_n  = 0;
    g_rate_wait_us = 0;
    scePthreadMutexUnlock(&g_rate_mtx);
}

long long dl_get_rate_limit(void)
{
    scePthreadMutexLock(&g_rate_mtx);
    long long v = g_rate_bps;
    scePthreadMutexUnlock(&g_rate_mtx);
    return v;
}

// 诊断快照：供 /api/rate 观测令牌桶是否真的在节流。
void dl_get_rate_stats(long long *bps, uint64_t *wait_n, uint64_t *wait_us)
{
    scePthreadMutexLock(&g_rate_mtx);
    if (bps)     *bps = g_rate_bps;
    if (wait_n)  *wait_n = g_rate_wait_n;
    if (wait_us) *wait_us = g_rate_wait_us;
    scePthreadMutexUnlock(&g_rate_mtx);
}

// 消耗 bytes 令牌；不足则在锁外等待，醒来后重新按全局时间补令牌再扣。
// 并发各路共享同一额度池，池余额只由全局时间决定，不会因并发而叠加超额。
// 限速为 0 时直接返回。
static void throttle_consume(size_t bytes)
{
    if (bytes == 0) return;
    scePthreadMutexLock(&g_rate_mtx);
    long long bps = g_rate_bps;
    scePthreadMutexUnlock(&g_rate_mtx);
    if (bps <= 0) return;

    scePthreadMutexLock(&g_rate_mtx);
    for (;;) {
        uint64_t now = sceKernelGetProcessTime();
        if (g_rate_last == 0) g_rate_last = now;
        uint64_t elapsed = now - g_rate_last;
        uint64_t refill  = (uint64_t)bps * elapsed / 1000000ULL;
        g_rate_tok += refill;
        if (g_rate_tok > (uint64_t)bps) g_rate_tok = (uint64_t)bps;
        g_rate_last = now;

        if (g_rate_tok >= bytes) {
            g_rate_tok -= bytes;
            scePthreadMutexUnlock(&g_rate_mtx);
            return;
        }
        // 不足：算出还需字节，解锁等待；醒来后回到循环重新补令牌、再判断，
        // 不把这一块免单放行，避免多路各自“睡一会放一块”把额度叠加上去。
        uint64_t need = bytes - g_rate_tok;
        uint64_t wait_us = need * 1000000ULL / (uint64_t)bps;
        scePthreadMutexUnlock(&g_rate_mtx);

        if (wait_us == 0) wait_us = 1;
        usleep((useconds_t)wait_us);

        scePthreadMutexLock(&g_rate_mtx);
        g_rate_wait_n++;
        g_rate_wait_us += wait_us;
    }
}

// 下载路径阶段日志：每次写都以追加方式打开 /data/dl_downloader.txt 再关闭。
// 不持有常驻句柄：server_start 会以 "w" 截断重开该文件，常驻旧句柄在截断后
// 写入位置不可靠（v31 实测下载阶段日志全丢），故改为每次 fopen("a")/fclose。
static void dl_logf(const char *fmt, ...)
{
    scePthreadMutexLock(&g_log_mtx);
    FILE *f = fopen("/data/dl_downloader.txt", "a");
    if (!f) { scePthreadMutexUnlock(&g_log_mtx); return; }
    // 时间戳：sceKernelGetProcessTime 返回微秒；日志带 t= 便于算分段速率、定位卡顿时刻。
    uint64_t now = sceKernelGetProcessTime();
    fprintf(f, "[t=%llu] ", (unsigned long long)now);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fflush(f);
    fclose(f);
    scePthreadMutexUnlock(&g_log_mtx);
}

// 统计 URL 里 "://" 出现次数：代理拼接 URL 会内嵌第二个 https://，PS4 SceHttp 解析需关注。
static int count_scheme(const char *url)
{
    int n = 0;
    if (!url) return 0;
    const char *p = url;
    while ((p = strstr(p, "://")) != NULL) { ++n; p += 3; }
    return n;
}

// ---------------------------------------------------------------------------
// 独立 HTTP/SSL/网络上下文：lane 按路持有 pool/ssl/http，tpl/conn/req 每轮新建删。
// 当前 DL_WORKERS=1，一次只跑一个任务，队列串行；lane 槽位跨暂停/跨任务常驻复用。
// 释放策略沿用 v6/v7 已验证模型：只删 req/conn/tpl，pool/ssl 不主动释放。
// ---------------------------------------------------------------------------
static int skip_ssl_callback(int libsslId, unsigned int verifyErr,
                            void * const sslCert[], int certNum, void *userArg);

// hctx（探测/串行兜底/安装提交）共用一套常驻重资源；hctx 非并行主力，用互斥锁串行访问。
static int  g_hctx_pool = 0, g_hctx_ssl = 0, g_hctx_http = 0;
static bool g_hctx_on = false;
static OrbisPthreadMutex g_hctx_mtx;

typedef struct {
    int pool, ssl, http, tpl;
} hctx_t;

static int hctx_init(hctx_t *c, const char *ua)
{
    if (!g_hctx_on) {
        g_hctx_pool = sceNetPoolCreate("dlhctx", HCTX_POOLSIZE, 0);
        if (g_hctx_pool < 0) { dl_logf("  [hctx] pool_err=0x%X\n", g_hctx_pool); c->pool = g_hctx_pool; return -1; }

        g_hctx_ssl = sceSslInit(HCTX_SSLSIZE);
        if (g_hctx_ssl < 0) { dl_logf("  [hctx] ssl_err=0x%X\n", g_hctx_ssl); return -1; }

        g_hctx_http = sceHttpInit(g_hctx_pool, g_hctx_ssl, HCTX_HTTPSIZE);
        if (g_hctx_http < 0) { dl_logf("  [hctx] http_err=0x%X\n", g_hctx_http); return -1; }

        g_hctx_on = true;
    }
    c->pool = g_hctx_pool;
    c->ssl  = g_hctx_ssl;
    c->http = g_hctx_http;

    c->tpl = sceHttpCreateTemplate(c->http, ua ? ua : "Mozilla/5.0 (PLAYSTATION 4; 1.00)",
                                   ORBIS_HTTP_VERSION_1_1, 1);
    if (c->tpl < 0) { dl_logf("  [hctx] tpl_err=0x%X\n", c->tpl); return -1; }

    sceHttpsSetSslCallback(c->tpl, skip_ssl_callback, NULL);
    sceHttpSetConnectTimeOut(c->tpl, TIMEOUT_CONNECT);
    sceHttpSetResolveTimeOut(c->tpl, TIMEOUT_RESOLVE);
    sceHttpSetSendTimeOut(c->tpl, TIMEOUT_SEND);
    sceHttpSetRecvTimeOut(c->tpl, TIMEOUT_RECV);
    return 0;
}

static void hctx_close(hctx_t *c)
{
    if (c->tpl > 0) sceHttpDeleteTemplate(c->tpl);
    c->tpl = 0;
    // pool/ssl/http 常驻复用，不释放。
}

// ---------------------------------------------------------------------------
// 独立上下文 lane（v6/v7 已真机验证模型：每路独立 pool/ssl/http，主线程串行建连，
// 并行阶段只读，避免共享 httpCtxId 并发竞争）。
// v2.1：pool/ssl/http 重资源按路常驻（只建一次，跨暂停/跨任务复用）；tpl 每轮新建删，
// 避免每轮 sceNetPoolCreate/sceSslInit/sceHttpInit 累积把全局 net pool 配额挤爆。
// ---------------------------------------------------------------------------
static int  g_lane_pool[LANE_COUNT] = {0};
static int  g_lane_ssl[LANE_COUNT]  = {0};
static int  g_lane_http[LANE_COUNT]= {0};
static bool g_lane_on[LANE_COUNT]   = {false};

typedef struct {
    char name[16];     // 定长拷贝：避免栈上局部 nm 地址复用导致各路日志标签串号
    const char *url;
    int  pool, ssl, http, tpl;
    int  conn, req;
    int  status, clType, sendRc, readRc;
    size_t clLen, bytes;
    off_t start;       // 本段在目标文件中的起始偏移
    off_t end;         // 本段在目标文件中的结束偏移（含）
    size_t written;    // 已写入字节
    int  task_id;
    bool paused;       // 下载线程检测到暂停标志置位
    size_t prog_acc;   // 中途打点累计字节（达阈值打一条进度日志，清零）
} lane_t;

#define LANE_MAX_RETRY 2   // 单路出错后 lane 级重连重试次数（不含首次）

static int skip_ssl_callback(int libsslId, unsigned int verifyErr,
                            void * const sslCert[], int certNum, void *userArg)
{
    (void)libsslId; (void)verifyErr; (void)sslCert; (void)certNum; (void)userArg;
    return 1;
}

static int lane_init(lane_t *lane, int idx)
{
    // 重资源（pool/ssl/http）按路常驻：首轮创建，之后复用；tpl 每轮新建删。
    if (!g_lane_on[idx]) {
        char poolname[24];
        snprintf(poolname, sizeof(poolname), "dllane%d", idx);

        g_lane_pool[idx] = sceNetPoolCreate(poolname, LANE_POOLSIZE, 0);
        if (g_lane_pool[idx] < 0) { dl_logf("  [%s] pool_err=0x%X\n", lane->name, g_lane_pool[idx]); return -1; }

        g_lane_ssl[idx] = sceSslInit(LANE_SSLSIZE);
        if (g_lane_ssl[idx] < 0) { dl_logf("  [%s] ssl_err=0x%X\n", lane->name, g_lane_ssl[idx]); return -1; }

        g_lane_http[idx] = sceHttpInit(g_lane_pool[idx], g_lane_ssl[idx], LANE_HTTPSIZE);
        if (g_lane_http[idx] < 0) { dl_logf("  [%s] http_err=0x%X\n", lane->name, g_lane_http[idx]); return -1; }

        g_lane_on[idx] = true;
    }
    lane->pool = g_lane_pool[idx];
    lane->ssl  = g_lane_ssl[idx];
    lane->http = g_lane_http[idx];

    lane->tpl = sceHttpCreateTemplate(lane->http, "Mozilla/5.0 (PLAYSTATION 4; 1.00)",
                                      ORBIS_HTTP_VERSION_1_1, 1);
    if (lane->tpl < 0) { dl_logf("  [%s] tpl_err=0x%X\n", lane->name, lane->tpl); return -1; }

    sceHttpsSetSslCallback(lane->tpl, skip_ssl_callback, NULL);
    sceHttpSetConnectTimeOut(lane->tpl, TIMEOUT_CONNECT);
    sceHttpSetResolveTimeOut(lane->tpl, TIMEOUT_RESOLVE);
    sceHttpSetSendTimeOut(lane->tpl, TIMEOUT_SEND);
    sceHttpSetRecvTimeOut(lane->tpl, TIMEOUT_RECV);
    dl_logf("  [%s] init_ok pool=0x%X ssl=0x%X http=0x%X tpl=0x%X%s\n",
            lane->name, lane->pool, lane->ssl, lane->http, lane->tpl,
            g_lane_on[idx] ? " (reused)" : "");
    return 0;
}

static int lane_open(lane_t *lane, const char *url, off_t rs, off_t re)
{
    lane->url = url;
    lane->conn = sceHttpCreateConnectionWithURL(lane->tpl, url, 1);
    if (lane->conn < 0) { dl_logf("  [%s] conn_err=0x%X\n", lane->name, lane->conn); return -1; }

    lane->req = sceHttpCreateRequestWithURL(lane->conn, ORBIS_METHOD_GET, url, 0);
    if (lane->req < 0) { dl_logf("  [%s] req_err=0x%X\n", lane->name, lane->req); return -1; }

    char range[96];
    snprintf(range, sizeof(range), "bytes=%llu-%llu",
             (unsigned long long)rs, (unsigned long long)re);
    sceHttpAddRequestHeader(lane->req, "Range", range, 0);
    sceHttpAddRequestHeader(lane->req, "Accept-Encoding", "identity", 0);

    lane->sendRc = sceHttpSendRequest(lane->req, NULL, 0);
    if (lane->sendRc < 0) { dl_logf("  [%s] send_err=0x%X\n", lane->name, lane->sendRc); return -1; }

    if (sceHttpGetStatusCode(lane->req, &lane->status) < 0) lane->status = -1;
    if (sceHttpGetResponseContentLength(lane->req, &lane->clType, &lane->clLen) < 0) {
        lane->clType = -1; lane->clLen = 0;
    }
    dl_logf("  [%s] open status=%d clType=%d clLen=%zu sendRc=0x%X range=%s\n",
            lane->name, lane->status, lane->clType, lane->clLen, lane->sendRc, range);
    return 0;
}

// 单轮连接内读到底：读一块就按偏移 pwrite 到目标文件（多线程共享同一 fd，pwrite 带显式
// 偏移，不依赖文件位置指针，线程安全）。每写一块累加共享进度并回传。
// 返回 0=本段读完；1=被暂停标志中断；-1=读/写出错。
static int lane_read_once(lane_t *lane, int fd, size_t total,
                          size_t *shared_done, unsigned char *buf)
{
    while (1) {
        // 每块后轮询暂停标志：用户暂停时尽快退出当前连接，保留已落盘分片。
        if (store_task_state(lane->task_id) == TASK_PAUSED) {
            lane->paused = true;
            return 1;
        }
        int r = sceHttpReadData(lane->req, buf, DL_BUF);
        if (r < 0) { dl_logf("  [%s] read_err=0x%X written=%zu\n", lane->name, r, lane->written); return -1; }
        if (r == 0) return 0;
        off_t off = (off_t)lane->start + (off_t)lane->written;
        ssize_t w = pwrite(fd, buf, (size_t)r, off);
        if (w < 0 || (size_t)w != (size_t)r) { dl_logf("  [%s] pwrite_err off=%zd\n", lane->name, w); return -1; }
        lane->written += (size_t)r;
        lane->bytes   += (size_t)r;
        // 中途打点：每累计约 2MB 打一次该路已写字节，供真机日志比对各路曲线（诊断用，不改下载行为）。
        lane->prog_acc += (size_t)r;
        if (lane->prog_acc >= (2u * 1024u * 1024u)) {
            dl_logf("  [%s] progress written=%zu\n", lane->name, lane->written);
            lane->prog_acc = 0;
        }
        throttle_consume((size_t)r);
        if (shared_done) {
            // 两路线程并发累加，必须用原子读-改-写，否则丢更新会让进度偏小。
            size_t new_done = __sync_add_and_fetch(shared_done, (size_t)r);
            store_set_task_progress(lane->task_id, new_done, total);
        }
    }
}

// 并行线程：负责建立/重连本路连接，lane 级有限次重试；任一轮读完或被暂停即退出。
// 重连从本路已落盘偏移续拉，不回退已下载分片。
static void lane_read_write(lane_t *lane, int fd, int task_id, size_t total,
                            size_t *shared_done)
{
    unsigned char *buf = (unsigned char *)malloc(DL_BUF);
    // written 保留主线程从 meta 读回的断点偏移，不清零；bytes 仅记本次连接累计。
    lane->bytes = 0;
    lane->paused = false;
    lane->prog_acc = 0;
    lane->task_id = task_id;
    lane->readRc = 0;
    if (!buf) { lane->readRc = -1; return; }

    off_t span = lane->end - lane->start + 1;
    // 本段基线已写满（含 meta 误记已满）：直接判完成，不再发起越界 Range，避免 416 收尾失败。
    if (lane->written >= (size_t)span) { free(buf); lane->readRc = 0; return; }

    int final_rc = -1;
    for (int attempt = 0; attempt <= LANE_MAX_RETRY; ++attempt) {
        // 清理上一轮残留连接（模板/池/SSL 保留）。
        if (lane->req > 0)  { sceHttpDeleteRequest(lane->req); lane->req = 0; }
        if (lane->conn > 0) { sceHttpDeleteConnection(lane->conn); lane->conn = 0; }

        off_t rs = lane->start + (off_t)lane->written;
        if (lane_open(lane, lane->url, rs, lane->end) != 0) {
            dl_logf("  [%s] attempt=%d open_fail\n", lane->name, attempt);
            final_rc = -1;
            if (attempt < LANE_MAX_RETRY) { usleep(300 * 1000); continue; }
            break;
        }
        if (lane->status != 206) {
            // 源站不支持分片区间：重试无意义，直接判失败。
            dl_logf("  [%s] status=%d (not 206) -> no retry\n", lane->name, lane->status);
            final_rc = -1;
            break;
        }
        int rr = lane_read_once(lane, fd, total, shared_done, buf);
        if (rr == 1) { final_rc = 0; break; }       // 暂停，正常退出
        if (rr == 0) { final_rc = 0; break; }       // 本段读完
        dl_logf("  [%s] attempt=%d io_err written=%zu -> reconnect\n", lane->name, attempt, lane->written);
        final_rc = -1;
        if (attempt < LANE_MAX_RETRY) { usleep(300 * 1000); continue; }
        break;
    }
    free(buf);
    lane->readRc = final_rc;
}

static void lane_close(lane_t *lane)
{
    if (lane->req > 0)  sceHttpDeleteRequest(lane->req);
    if (lane->conn > 0) sceHttpDeleteConnection(lane->conn);
    if (lane->tpl > 0)  sceHttpDeleteTemplate(lane->tpl);
}

// v2.8 实验：任务间隙复刻「进程重启」清理。
// 现象：首快次慢三更慢，退出进程重进即恢复快 → 累积在进程内常驻上下文。
// 按官方样例 net_http/main.c http_end 顺序销毁：HttpTerm → SslTerm → NetPoolDestroy，
// 下个任务 lane_init 检测槽位 off 后全新 Init。仅在 worker 任务间隙调用（9 路下载线程已
// join、req/conn/tpl 已删），不在下载中途回收。hctx（probe/serial/installer 串行非主力）
// 本轮保持常驻，先只回收 9 路 lane，缩小变量。
static void lane_ctx_recycle(void)
{
    for (int i = 0; i < LANE_COUNT; ++i) {
        if (!g_lane_on[i]) continue;
        int http = g_lane_http[i];
        int ssl  = g_lane_ssl[i];
        int pool = g_lane_pool[i];
        dl_logf("  [lane%d] recycle begin http=0x%X ssl=0x%X pool=0x%X\n", i, http, ssl, pool);

        int rc_h = (http > 0) ? sceHttpTerm(http) : 0;
        int rc_s = (ssl  > 0) ? sceSslTerm(ssl)  : 0;
        int rc_n = (pool > 0) ? sceNetPoolDestroy(pool) : 0;
        dl_logf("  [lane%d] recycle rc http=0x%X ssl=0x%X net=0x%X\n", i, rc_h, rc_s, rc_n);

        g_lane_on[i]   = false;
        g_lane_http[i] = 0;
        g_lane_ssl[i]  = 0;
        g_lane_pool[i] = 0;
    }
}

// 判定字符串是否像 URL（含 scheme://）。
static bool looks_like_url(const char *s)
{
    return s && strstr(s, "://") != NULL;
}

// 清洗出安全文件名：剔除路径分隔符、冒号、通配符、引号与控制字符；
// 名称为空或本身就是链接时，从 url 取末段；清洗后仍为空用 download.bin。
// 后端不信任前端传入的名称，落盘前必须过这道清洗，避免路径含非法字符导致 open 失败。
void sanitize_name(const char *name, const char *url, char *out, size_t cap)
{
    char tmp[256];
    bool from_url = !(name && name[0] && !looks_like_url(name));
    const char *src = from_url ? url : name;
    const char *slash = strrchr(src, '/');
    const char *base = slash ? slash + 1 : src;
    // 仅从链接取名时才截掉 ? 后的查询串；自定义名只删非法字符、不截尾。
    const char *q = from_url ? strchr(base, '?') : NULL;
    size_t n = q ? (size_t)(q - base) : strlen(base);
    size_t o = 0;
    for (size_t i = 0; i < n; ++i) {
        char c = base[i];
        if (c == '/' || c == '\\' || c == ':' || c == '?' || c == '*' ||
            c == '"' || c == '<' || c == '>' || c == '|' ||
            (unsigned char)c < 32) continue;
        if (o + 1 < sizeof(tmp)) tmp[o++] = c;
    }
    tmp[o] = '\0';
    while (o > 0 && (tmp[o - 1] == '.' || tmp[o - 1] == ' ')) tmp[--o] = '\0';
    size_t s = 0;
    while (tmp[s] == ' ' || tmp[s] == '.') s++;
    if (s > 0) { memmove(tmp, tmp + s, o - s + 1); o -= s; }
    if (tmp[0] == '\0') snprintf(tmp, sizeof(tmp), "download.bin");
    snprintf(out, cap, "%s", tmp);
}

// RPI 安装器只收以 .pkg 结尾的绝对路径；短链末段常无扩展名，统一补 .pkg。
static void ensure_pkg_suffix(char *name, size_t cap)
{
    size_t n = strlen(name);
    if (n >= 4 && strcasecmp(name + n - 4, ".pkg") == 0) return;
    if (n + 4 >= cap) return;
    strcat(name, ".pkg");
}

// 回读整包流式计算 SHA-256 并回填任务记录。分块处理，不整包入内存，支持大文件。
// 由后台哈希线程调用：任务记录可能已被删除/清空，回填前 store 接口按 id 查找；
// 文件可能已被删，open 失败直接返回，不触碰任何任务指针。
static void hash_file(int id, const char *path)
{
    if (!path || !path[0]) return;
    int rd = open(path, O_RDONLY, 0);
    if (rd < 0) { dl_logf("  hash skip open_fail id=%d\n", id); return; }
    struct stat dst;
    fstat(rd, &dst);

    sha256_context ctx;
    sha256_init(&ctx);
    sha256_starts(&ctx, 0);

    unsigned char buf[HASH_BUF];
    size_t got = 0;
    while (1) {
        ssize_t r = pread(rd, buf, HASH_BUF, (off_t)got);
        if (r < 0) break;
        if (r == 0) break;
        sha256_update(&ctx, buf, (size_t)r);
        got += (size_t)r;
    }
    unsigned char digest[32];
    sha256_finish(&ctx, digest);
    sha256_free(&ctx);
    close(rd);

    if (got == (size_t)dst.st_size && dst.st_size > 0) {
        char hex[65];
        static const char h[] = "0123456789abcdef";
        for (int i = 0; i < 32; ++i) {
            hex[i * 2]     = h[(digest[i] >> 4) & 0x0F];
            hex[i * 2 + 1] = h[digest[i] & 0x0F];
        }
        hex[64] = '\0';
        store_set_task_hash(id, hex);
        dl_logf("  hash_ok id=%d size=%lld sha=%s\n", id, (long long)dst.st_size, hex);
    } else {
        dl_logf("  hash_mismatch id=%d got=%lld size=%lld\n", id, (long long)got, (long long)dst.st_size);
    }
}

// ---- 后台哈希队列：落盘并改名完成后，把哈希计算丢到后台线程，不阻塞任务完成与安装 ----
// 队列元素为独立拷贝（id + 路径），不持有 task_t 指针；复用已验证的互斥锁 + 轮询 usleep 模式，
// 不引入条件变量。同一 id 重复入队自动去重。
#define HASH_Q_MAX   DL_MAX_TASKS
struct hash_item { int id; char path[512]; };
static OrbisPthreadMutex g_hash_mtx;
static struct hash_item g_hash_q[HASH_Q_MAX];
static int g_hash_n = 0;

static void hash_enqueue(int id, const char *path)
{
    if (id < 0 || !path || !path[0]) return;
    scePthreadMutexLock(&g_hash_mtx);
    int dup = 0;
    for (int i = 0; i < g_hash_n; ++i)
        if (g_hash_q[i].id == id) { dup = 1; break; }
    if (!dup && g_hash_n < HASH_Q_MAX) {
        g_hash_q[g_hash_n].id = id;
        snprintf(g_hash_q[g_hash_n].path, sizeof(g_hash_q[g_hash_n].path), "%s", path);
        g_hash_n++;
    }
    scePthreadMutexUnlock(&g_hash_mtx);
}

static int hash_dequeue(struct hash_item *out)
{
    int got = 0;
    scePthreadMutexLock(&g_hash_mtx);
    if (g_hash_n > 0) {
        *out = g_hash_q[0];
        for (int i = 0; i < g_hash_n - 1; ++i) g_hash_q[i] = g_hash_q[i + 1];
        g_hash_n--;
        got = 1;
    }
    scePthreadMutexUnlock(&g_hash_mtx);
    return got;
}

// 作废指定 id 的待算哈希项：任务重试/重新下载启动时调用，避免后台线程读到半成品回填错哈希。
static void hash_cancel(int id)
{
    scePthreadMutexLock(&g_hash_mtx);
    int w = 0;
    for (int i = 0; i < g_hash_n; ++i)
        if (g_hash_q[i].id != id) g_hash_q[w++] = g_hash_q[i];
    g_hash_n = w;
    scePthreadMutexUnlock(&g_hash_mtx);
}

static void *hash_thread(void *arg)
{
    (void)arg;
    dl_logf("=== hash_thread started ===\n");
    for (;;) {
        struct hash_item it;
        if (!hash_dequeue(&it)) { usleep(300 * 1000); continue; }
        hash_file(it.id, it.path);
    }
    return NULL;
}

// 单次探测：用给定方法建连发请求，从 Content-Length 取整包大小。
// 不遍历响应头（SDK 无范例/无释放函数，历史 v2/v3 崩溃源）。
// drain=true 排空 body（HEAD 无 body，廉价）；drain=false 读完头立即断开，不拉整包（GET 探测专用）。
static int probe_request(hctx_t *c, const char *url, int method,
                         int drain, off_t *total)
{
    *total = -1;
    int conn = sceHttpCreateConnectionWithURL(c->tpl, url, 1);
    if (conn < 0) { dl_logf("  probe conn_err=0x%X\n", conn); return -1; }

    int req = sceHttpCreateRequestWithURL(conn, method, url, 0);
    if (req < 0) { dl_logf("  probe req_err=0x%X\n", req); sceHttpDeleteConnection(conn); return -1; }
    // 禁用 gzip 压缩，避免 Content-Length 取成压缩后长度导致总大小基准失真。
    sceHttpAddRequestHeader(req, "Accept-Encoding", "identity", 0);

    int sr = sceHttpSendRequest(req, NULL, 0);
    int status = -1;
    int clType = -1; size_t clLen = 0;
    if (sr < 0) { dl_logf("  probe send_err=0x%X\n", sr); }
    else {
        sceHttpGetStatusCode(req, &status);
        if (sceHttpGetResponseContentLength(req, &clType, &clLen) < 0) { clType = -1; clLen = 0; }
        dl_logf("  probe method=%d status=%d clType=%d clLen=%zu sendRc=0x%X\n",
                method, status, clType, clLen, sr);
        if ((status == 200 || status == 206) && clLen > 0) *total = (off_t)clLen;
    }

    if (drain) {
        unsigned char db[DL_BUF];
        while (sceHttpReadData(req, db, DL_BUF) > 0) {}
    }
    sceHttpDeleteRequest(req); sceHttpDeleteConnection(conn);
    return (*total > 0) ? 0 : -1;
}

// 探测源站整包大小：先 HEAD（无 body）；部分短链/CDN 只允许 GET、HEAD 回 404，
// 此时复用同一上下文补一次普通 GET 取 Content-Length（读完头即断开，不拉整包）。
// 返回 0 取到大小并填 total；-1 探测失败（上层回落单连接兜底）。
static int probe_remote(const char *url, off_t *total)
{
    *total = -1;
    dl_logf("=== probe url_scheme=%d len=%zu url=%s\n",
            count_scheme(url), strlen(url), url);

    scePthreadMutexLock(&g_hctx_mtx);
    hctx_t c;
    memset(&c, 0, sizeof(c));
    if (hctx_init(&c, "Mozilla/5.0 (PLAYSTATION 4; 1.00)") != 0) {
        scePthreadMutexUnlock(&g_hctx_mtx);
        return -1;
    }

    // 跟随短链/CDN 的 302/301 跳转，否则探测到的是跳转页长度；与串行下载保持一致。
    sceHttpSetAutoRedirect(c.tpl, 1);

    if (probe_request(&c, url, ORBIS_METHOD_HEAD, 1, total) != 0) {
        dl_logf("  probe HEAD miss -> GET fallback\n");
        if (probe_request(&c, url, ORBIS_METHOD_GET, 0, total) != 0) {
            dl_logf("  probe no_content_length -> serial fallback\n");
        }
    }
    if (*total > 0) dl_logf("  probe ok total=%lld\n", (long long)*total);

    hctx_close(&c);
    scePthreadMutexUnlock(&g_hctx_mtx);
    return (*total > 0) ? 0 : -1;
}

// ---------------------------------------------------------------------------
// 分片断点续传 sidecar：每个 .part 配一个 .part.meta，记录各路已写字节偏移。
// 暂停/中断后保留，下次各路从各自偏移续拉；meta 缺失/损坏/大小不符回退全新下载。
// 格式（单行，分号分隔）：dlmeta1;total=<n>;lanes=<n>;w0=..;w1=..;...
// meta 只在主线程（parallel 启动/join 后）读写，lane 线程只改自身 written，无并发写。
// ---------------------------------------------------------------------------
static void meta_path(const char *part_path, char *out, size_t cap)
{
    snprintf(out, cap, "%s.meta", part_path);
}

// 保存各路已写字节：先写 tmp 再 rename，避免半截损坏。
static void meta_save(const char *part_path, off_t total,
                      const lane_t *l, int n)
{
    char mp[620], tmp[620];
    meta_path(part_path, mp, sizeof(mp));
    snprintf(tmp, sizeof(tmp), "%s.tmp", mp);

    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "dlmeta1;total=%lld;lanes=%d", (long long)total, n);
    for (int i = 0; i < n; ++i)
        fprintf(f, ";w%d=%zu", i, l[i].written);
    fflush(f);
    fclose(f);
    rename(tmp, mp);
}

// 读回各路已写字节并校验。返回 0=有效（init_w 已填）；-1=无效，应全新下载。
// 校验：版本头、total 一致、lanes 一致、每路 written 不超出本路区间。
static int meta_load(const char *part_path, off_t total,
                     size_t *init_w, int n)
{
    char mp[620];
    meta_path(part_path, mp, sizeof(mp));
    FILE *f = fopen(mp, "r");
    if (!f) return -1;
    char buf[1024];
    size_t rd = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[rd] = '\0';

    // "dlmeta1;" 共 8 个字符（不含结尾 \0）；比较长度必须与字面量一致，
    // 否则第 9 字节拿文件内容去和字符串终止符 \0 比，恒不匹配，续传被误判无效。
    if (strncmp(buf, "dlmeta1;", 8) != 0) {
        dl_logf("  meta invalid: bad head, raw=%.40s\n", buf);
        return -1;
    }

    long long m_total = -1;
    int m_lanes = -1;
    size_t w[LANE_COUNT];
    for (int i = 0; i < n; ++i) w[i] = 0;

    char *p = buf;
    while (*p) {
        char *semi = strchr(p, ';');
        size_t slen = semi ? (size_t)(semi - p) : strlen(p);
        char seg[64];
        size_t k = slen < sizeof(seg) - 1 ? slen : sizeof(seg) - 1;
        memcpy(seg, p, k); seg[k] = '\0';

        long long v; int idx;
        if (sscanf(seg, "total=%lld", &v) == 1) m_total = v;
        else if (sscanf(seg, "lanes=%d", &m_lanes) == 1) {}
        // w%d=%lld 含两个转换，sscanf 返回 2（不是 1）；判断必须用 >=1，否则各路偏移读不回、全清零。
        else if (sscanf(seg, "w%d=%lld", &idx, &v) >= 1) {
            if (idx >= 0 && idx < n) w[idx] = (size_t)v;
        }
        if (!semi) break;
        p = semi + 1;
    }

    if (m_total != total || m_lanes != n) {
        dl_logf("  meta invalid: total=%lld/%lld lanes=%d/%d raw=%.40s\n",
                (long long)m_total, (long long)total, m_lanes, n, buf);
        return -1;
    }

    off_t seg = total / n;
    for (int i = 0; i < n; ++i) {
        off_t lo = (off_t)i * seg;
        off_t hi = (i == n - 1) ? total - 1 : (off_t)(i + 1) * seg - 1;
        off_t span = hi - lo + 1;
        if ((off_t)w[i] > span) {
            dl_logf("  meta invalid: lane%d w=%zu span=%ld\n", i, w[i], (long)span);
            return -1;
        }
        init_w[i] = w[i];
    }
    return 0;
}

typedef struct { lane_t *lane; int fd; int task_id; size_t total; size_t *shared_done; } th_arg_t;

static void *lane_rw_thread(void *arg)
{
    th_arg_t *a = (th_arg_t *)arg;
    lane_read_write(a->lane, a->fd, a->task_id, a->total, a->shared_done);
    return NULL;
}

// 并发分片下载（仅用于全新下载：part 文件不存在）。
// 按 LANE_COUNT 均分区间，并行读、按偏移写盘，完成后校验大小。
// 注：不做 ftruncate 一次性预占大文件（v29 真机崩溃嫌疑点），沿用 v7 已验证模型：
// open 后直接 pwrite 到对应偏移，空穴由文件系统补零，避免一次性触发大文件预分配。
static int download_parallel(task_t *t, const char *part_path, const char *url,
                             off_t total, char *err, size_t errcap)
{
    lane_t l[LANE_COUNT];
    th_arg_t arg[LANE_COUNT];
    OrbisPthread th[LANE_COUNT];
    OrbisPthreadAttr attr;
    memset(l, 0, sizeof(l));

    size_t init_w[LANE_COUNT] = {0};
    struct stat pre;
    bool part_existed = (stat(part_path, &pre) == 0);
    if (part_existed && meta_load(part_path, total, init_w, LANE_COUNT) != 0) {
        // meta 无效（损坏/大小或路数不符）：不可安全续，按全新处理；上层回退时会清理残留。
        dl_logf("  parallel meta invalid -> fresh download\n");
        for (int i = 0; i < LANE_COUNT; ++i) init_w[i] = 0;
    }

    int fd = open(part_path, O_RDWR | O_CREAT | O_NOFOLLOW, 0644);
    if (fd < 0) {
        int en = errno;
        dl_logf("  parallel open_err=-1 errno=%d path=%s\n", en, part_path);
        snprintf(err, errcap, "open_err=-1 errno=%d", en);
        return -1;
    }
    dl_logf("  parallel fd=%d total=%lld path=%s\n", fd, (long long)total, part_path);

    off_t seg = total / LANE_COUNT;
    for (int i = 0; i < LANE_COUNT; ++i) {
        snprintf(l[i].name, sizeof(l[i].name), "lane%d", i);
        l[i].url = url;
        l[i].task_id = t->id;
        l[i].start = (off_t)i * seg;
        l[i].end = (i == LANE_COUNT - 1) ? total - 1 : (off_t)(i + 1) * seg - 1;
        l[i].written = init_w[i];
        dl_logf("  parallel lane%d range=%lld-%lld resume=%zu\n", i,
                (long long)l[i].start, (long long)l[i].end, l[i].written);

        if (lane_init(&l[i], i) != 0) {
            // 回滚本轮已成功初始化的路，避免当轮上下文泄漏；分片与 meta 保留。
            for (int k = 0; k < i; ++k) lane_close(&l[k]);
            close(fd);
            snprintf(err, errcap, "lane_init_err=%d", i);
            return -1;
        }
    }

    // 续传基线：meta 读回的各路已写字节计入起始进度，避免进度条从 0 重新爬。
    size_t base = 0;
    for (int i = 0; i < LANE_COUNT; ++i) base += init_w[i];
    size_t done = base;
    size_t shared_done = base;
    store_set_task_progress(t->id, base, (size_t)total);
    scePthreadAttrInit(&attr);
    scePthreadAttrSetdetachstate(&attr, ORBIS_PTHREAD_CREATE_JOINABLE);
    scePthreadAttrSetstacksize(&attr, WORKER_STACK);
    for (int i = 0; i < LANE_COUNT; ++i) {
        arg[i].lane = &l[i]; arg[i].fd = fd;
        arg[i].task_id = t->id; arg[i].total = (size_t)total; arg[i].shared_done = &shared_done;
        int crc = scePthreadCreate(&th[i], &attr, (void *)lane_rw_thread, &arg[i], "laneRW");
        dl_logf("  parallel create[%d]_rc=0x%X\n", i, crc);
        if (crc != 0) { close(fd); snprintf(err, errcap, "lane_thread_err=%d", i); return -1; }
    }
    scePthreadAttrDestroy(&attr);

    bool paused = false;
    for (int i = 0; i < LANE_COUNT; ++i) {
        scePthreadJoin(th[i], NULL);
        dl_logf("  parallel lane%d joined written=%zu bytes=%zu readRc=0x%X paused=%d\n",
                i, l[i].written, l[i].bytes, l[i].readRc, l[i].paused);
        if (l[i].readRc != 0) {
            close(fd);
            for (int k = 0; k < LANE_COUNT; ++k) lane_close(&l[k]);
            snprintf(err, errcap, "lane%d_read_err=0x%X", i, l[i].readRc);
            return -1;
        }
        done += l[i].bytes;   // 暂停/读完都计入已下载字节（bytes 为本次线程新读，不含基线）
        if (l[i].paused) paused = true;
    }

    struct stat st;
    fstat(fd, &st);
    close(fd);
    for (int i = 0; i < LANE_COUNT; ++i) lane_close(&l[i]);

    // 落盘前把各路偏移钳制在本段区间内，防止越界脏值写进 meta。
    for (int i = 0; i < LANE_COUNT; ++i) {
        off_t lo = (off_t)i * seg;
        off_t hi = (i == LANE_COUNT - 1) ? total - 1 : (off_t)(i + 1) * seg - 1;
        off_t sp = hi - lo + 1;
        if ((off_t)l[i].written > sp) l[i].written = (size_t)sp;
    }
    // 保存各路最新偏移到 meta：暂停/完成都留最新进度，供下次分片续传。
    meta_save(part_path, total, l, LANE_COUNT);

    // 暂停退出：已下载字节按各路实际 written 求和；稀疏文件 st_size 是最高偏移、含空穴补零，不能当已下载字节。
    if (paused) {
        store_set_task_progress(t->id, done, (size_t)total);
        dl_logf("  parallel paused written=%zu part=%lld\n", done, (long long)st.st_size);
        return 1;
    }

    dl_logf("  parallel fstat size=%lld total=%lld\n", (long long)st.st_size, (long long)total);
    if ((off_t)st.st_size != total) {
        snprintf(err, errcap, "size_mismatch=%lld/%lld",
                 (long long)st.st_size, (long long)total);
        return -1;
    }
    store_set_task_progress(t->id, (size_t)st.st_size, (size_t)total);
    return 0;
}

#define SERIAL_MAX_RETRY 3

// 单连接下载（源站不支持 206、分片失败兜底，或断点续传）。
// 断点续传：part 文件已存在且为顺序写前缀时，发 Range 从已有偏移续拉；
// 若源站回 200（忽略 Range），则截断整包重写。读/写出错后有限次重试，
// 每次从已落盘偏移继续，不再从头整包下载。
static int download_serial(task_t *t, const char *part_path, off_t total,
                            char *err, size_t errcap)
{
    scePthreadMutexLock(&g_hctx_mtx);
    unsigned char *buf = (unsigned char *)malloc(DL_BUF);
    if (!buf) { snprintf(err, errcap, "malloc_fail"); dl_logf("  serial malloc_fail\n"); scePthreadMutexUnlock(&g_hctx_mtx); return -1; }

    off_t have = 0;
    {
        struct stat ps;
        if (stat(part_path, &ps) == 0) have = ps.st_size;
    }
    // 残留前缀达到/超过整包大小（稀疏空穴被计入、损坏/错位）：不可续，从头重写。
    // 否则从 have==total 偏移发起 Range（bytes=total-）属于越界区间，源站必回 416。
    if (total > 0 && have >= total) {
        dl_logf("  serial corrupt prefix have=%lld total=%lld -> restart\n",
                (long long)have, (long long)total);
        have = 0;
    }

    int rc = -1;
    int attempts = 0;

    while (attempts <= SERIAL_MAX_RETRY) {
        hctx_t c; memset(&c, 0, sizeof(c));
        int conn = 0, req = 0, sr = 0;
        int status = -1, clType = -1;
        size_t clLen = 0, written = 0;
        int fd = -1;
        bool resume = false;
        bool io_err = false;
        bool paused = false;
        char io_errc[256] = {0};
        off_t attempt_have = have;

        dl_logf("  serial attempt=%d have=%lld total=%lld\n",
                attempts, (long long)have, (long long)total);

        if (hctx_init(&c, "Mozilla/5.0 (PLAYSTATION 4; 1.00)") != 0) {
            snprintf(err, errcap, "hctx_init_fail");
            break;
        }
        sceHttpSetAutoRedirect(c.tpl, 1);

        conn = sceHttpCreateConnectionWithURL(c.tpl, t->url, 1);
        if (conn < 0) { snprintf(err, errcap, "conn_err=0x%X", conn); dl_logf("  serial conn_err=0x%X\n", conn); goto ser_cleanup; }

        req = sceHttpCreateRequestWithURL(conn, ORBIS_METHOD_GET, t->url, 0);
        if (req < 0) { snprintf(err, errcap, "req_err=0x%X", req); dl_logf("  serial req_err=0x%X\n", req); goto ser_cleanup; }

        if (have > 0) {
            char range[96];
            snprintf(range, sizeof(range), "bytes=%llu-", (unsigned long long)have);
            sceHttpAddRequestHeader(req, "Range", range, 0);
            dl_logf("  serial resume off=%lld range=%s\n", (long long)have, range);
        }
        sceHttpAddRequestHeader(req, "Accept-Encoding", "identity", 0);

        sr = sceHttpSendRequest(req, NULL, 0);
        if (sr < 0) { snprintf(err, errcap, "send_err=0x%X", sr); dl_logf("  serial send_err=0x%X\n", sr); goto ser_cleanup; }

        if (sceHttpGetStatusCode(req, &status) < 0) status = -1;
        if (sceHttpGetResponseContentLength(req, &clType, &clLen) < 0) { clType = -1; clLen = 0; }
        dl_logf("  serial status=%d clType=%d clLen=%zu have=%lld\n", status, clType, clLen, (long long)have);

        if (status < 200 || status >= 300) {
            snprintf(err, errcap, "http_status=%d", status);
            goto ser_cleanup;
        }

        // 源站忽略 Range（回 200 整包）：残留前缀不可用，截断重写。
        if (have > 0 && status == 200) {
            dl_logf("  serial server ignored Range (200) -> truncate restart\n");
            have = 0; attempt_have = 0; resume = false;
        } else if (have > 0 && status == 206) {
            resume = true;
        }

        // probe 没拿到总大小时，用本次响应头补全：200 整包 clLen 即整包；
        // 206 续传 clLen 为剩余段长度，整包 = have + clLen。回填后进度条才有总大小可画。
        if (total <= 0 && clLen > 0) {
            total = (status == 206) ? ((off_t)have + (off_t)clLen) : (off_t)clLen;
            t->size = (size_t)total;
            dl_logf("  serial total backfilled=%lld status=%d clLen=%zu have=%lld\n",
                    (long long)total, status, clLen, (long long)have);
        }

        fd = open(part_path, O_RDWR | O_CREAT | (resume ? 0 : O_TRUNC) | O_NOFOLLOW, 0644);
        if (fd < 0) {
            int en = errno;
            snprintf(err, errcap, "open_err=-1 errno=%d", en);
            dl_logf("  serial open_err=-1 errno=%d path=%s\n", en, part_path);
            goto ser_cleanup;
        }

        while (1) {
            // 每块后轮询暂停标志：用户暂停时尽快退出，保留已落盘前缀。
            if (store_task_state(t->id) == TASK_PAUSED) { paused = true; break; }
            int r = sceHttpReadData(req, buf, DL_BUF);
            if (r < 0) { snprintf(io_errc, sizeof(io_errc), "read_err=0x%X", r); io_err = true; break; }
            if (r == 0) break;
            off_t off = attempt_have + (off_t)written;
            ssize_t w = pwrite(fd, buf, (size_t)r, off);
            if (w < 0 || (size_t)w != (size_t)r) {
                snprintf(io_errc, sizeof(io_errc), "pwrite_err off=%zd want=%d", w, r);
                io_err = true; break;
            }
            written += (size_t)r;
            throttle_consume((size_t)r);
            // total 未知时总大小留 0（前端显示大小未知、不画假满百分比），只回写已下载字节。
            store_set_task_progress(t->id, (size_t)attempt_have + written, total > 0 ? (size_t)total : 0);
        }

        if (paused) {
            // 暂停：保留前缀，累积已落盘偏移，不再重试。
            have = attempt_have + written;
            store_set_task_progress(t->id, (size_t)have, total > 0 ? (size_t)total : 0);
            rc = 1;
            dl_logf("  serial paused have=%lld\n", (long long)have);
        } else if (!io_err) {
            struct stat st;
            if (fstat(fd, &st) == 0) t->size = (size_t)st.st_size;
            rc = 0;
            dl_logf("  serial done written=%zu size=%zu have=%lld\n", written, t->size, (long long)attempt_have);
        } else {
            have = attempt_have + written;  // 累积已落盘偏移，下次从这里续。
            dl_logf("  serial io_err=%s written=%zu have=%lld\n", io_errc, written, (long long)have);
        }

    ser_cleanup:
        if (fd >= 0) close(fd);
        if (req > 0)  sceHttpDeleteRequest(req);
        if (conn > 0) sceHttpDeleteConnection(conn);
        hctx_close(&c);

        if (rc == 0 || rc == 1) break;

        if (attempts < SERIAL_MAX_RETRY) {
            if (io_err) snprintf(err, errcap, "%s", io_errc);
            usleep(io_err ? 500 * 1000 : 300 * 1000);
            ++attempts;
            continue;
        }
        if (io_err) snprintf(err, errcap, "%s", io_errc);
        break;
    }

    free(buf);
    scePthreadMutexUnlock(&g_hctx_mtx);
    return rc;
}

// 下载单个任务：先探测分片，支持则并发分片；失败/不支持回落单连接（可断点续传）。
static int download_one(task_t *t, char *err, size_t errcap)
{
    sanitize_name(t->name, t->url, t->name, sizeof(t->name));
    ensure_pkg_suffix(t->name, sizeof(t->name));
    snprintf(t->path, sizeof(t->path), "%s/%s", DL_DOWNLOAD_DIR, t->name);
    // worker 持有的是本地快照副本，path 必须按 id 回写任务表，否则 API/安装/重定位拿不到路径。
    store_set_task_path(t->id, t->path);

    char part_path[600];
    snprintf(part_path, sizeof(part_path), "%s.part", t->path);

    hash_cancel(t->id);
    dl_logf("--- task#%d start name=%s path=%s\n", t->id, t->name, t->path);

    // 成品已存在且大小与源站一致：视为已下载完成，直接校验哈希。
    struct stat final_st;
    bool final_ok = false;
    off_t total = -1;
    if (probe_remote(t->url, &total) == 0 && total > 0) {
        t->size = (size_t)total;
        store_set_task_progress(t->id, t->done_bytes, t->size);
        if (stat(t->path, &final_st) == 0 && (off_t)final_st.st_size == total) {
            final_ok = true;
            dl_logf("  task#%d final already complete size=%lld\n", t->id, (long long)final_st.st_size);
        }
    }

    if (!final_ok) {
        struct stat part_st;
        off_t have_part = 0;
        bool part_exists = (stat(part_path, &part_st) == 0);
        if (part_exists) have_part = part_st.st_size;

        char meta_p[620];
        meta_path(part_path, meta_p, sizeof(meta_p));
        bool meta_exists = (stat(meta_p, &part_st) == 0);

        // 孤儿 meta：分片实体已不在，meta 无意义，清理以免下次按全新覆盖时残留误导。
        if (!part_exists && meta_exists) {
            dl_logf("  task#%d orphan meta removed (part missing)\n", t->id);
            unlink(meta_p);
            meta_exists = false;
        }

        // 残留分片但无 meta：无法判定各路已落盘偏移；散写残留交串行顺序续传会写偏/
        // 从越界偏移发起 Range 而 416 死循环。清掉残留 part 与 meta，按全新并发下载。
        if (part_exists && !meta_exists) {
            dl_logf("  task#%d orphan part without meta removed -> fresh parallel\n", t->id);
            unlink(part_path);
            unlink(meta_p);
            part_exists = false;
        }

        int parallel_ok = 0;
        // 全新下载，或带有效分片 meta 的断点续传，走并发分片；
        // 有 .part 但无 meta（串行前缀/旧版散写残留），交给单连接顺序续传。
        if (total > 0 && (!part_exists || meta_exists)) {
            int p_rc = download_parallel(t, part_path, t->url, total, err, errcap);
            if (p_rc == 0) {
                parallel_ok = 1;
                dl_logf("  task#%d parallel_ok\n", t->id);
            } else if (p_rc == 1) {
                // 暂停：保留 .part + .meta，下次并发分片从各路偏移续传。
                dl_logf("  task#%d parallel paused, part+meta kept\n", t->id);
                return 1;
            } else if (meta_exists) {
                // 分片为稀疏写法，单连接串行续传会写偏；上下文/IO 失败保留分片与 meta，下次并发续传。
                dl_logf("  task#%d parallel_fail=%s, keep parts for parallel resume\n", t->id, err);
                return -1;
            } else {
                // 无 meta 的旧串行残留：回退单连接顺序续传。
                dl_logf("  task#%d parallel_fail=%s -> fallback serial\n", t->id, err);
            }
        } else {
            dl_logf("  task#%d part_resume have_part=%lld -> serial\n", t->id, (long long)have_part);
        }

        if (!parallel_ok) {
            int s_rc = download_serial(t, part_path, total, err, errcap);
            if (s_rc == 1) return 1;   // 串行暂停：保留连续前缀，下次从此续传
            if (s_rc != 0) {
                dl_logf("  task#%d serial_fail=%s\n", t->id, err);
                return -1;
            }
        }

        // 落盘完成：核对大小（有 total 时强制），再把 .part 改名为成品。
        struct stat done_st;
        if (stat(part_path, &done_st) != 0) {
            snprintf(err, errcap, "part_missing");
            return -1;
        }
        if (total > 0 && (off_t)done_st.st_size != total) {
            snprintf(err, errcap, "size_mismatch=%lld/%lld",
                     (long long)done_st.st_size, (long long)total);
            dl_logf("  task#%d %s\n", t->id, err);
            return -1;
        }
        // 覆盖旧成品后提交哈希。
        unlink(t->path);
        if (rename(part_path, t->path) != 0) {
            snprintf(err, errcap, "rename_fail");
            dl_logf("  task#%d rename_fail part=%s\n", t->id, part_path);
            return -1;
        }
        unlink(meta_p);   // 成品落定，清理分片断点元数据
    }

    hash_enqueue(t->id, t->path);
    dl_logf("  task#%d finish size=%zu hash deferred\n", t->id, t->size);
    return 0;
}

// 向本机 RPI（127.0.0.1:12800/add）提交本地路径入队安装。独立上下文，可被并发 worker 调用。
int installer_submit(const char *local_path, char *out, size_t cap)
{
    scePthreadMutexLock(&g_hctx_mtx);
    hctx_t c;
    memset(&c, 0, sizeof(c));
    int conn = 0, req = 0, sr = 0;
    int status = -1, rc = -1;
    if (out) out[0] = '\0';

    if (hctx_init(&c, "dl-installer") != 0) {
        snprintf(out, cap, "hctx=0x%X", c.tpl);
        scePthreadMutexUnlock(&g_hctx_mtx);
        return c.tpl;
    }

    conn = sceHttpCreateConnectionWithURL(c.tpl, "http://127.0.0.1:12800/add", 1);
    if (conn < 0) { snprintf(out, cap, "conn=0x%X", conn); rc = conn; goto cleanup; }

    req = sceHttpCreateRequestWithURL(conn, ORBIS_METHOD_POST, "http://127.0.0.1:12800/add", 0);
    if (req < 0) { snprintf(out, cap, "req=0x%X", req); rc = req; goto cleanup; }

    sceHttpSetRequestContentLength(req, strlen(local_path));
    sr = sceHttpSendRequest(req, local_path, strlen(local_path));
    if (sr < 0) { snprintf(out, cap, "send=0x%X", sr); rc = sr; goto cleanup; }

    sceHttpGetStatusCode(req, &status);
    {
        unsigned char rb[512]; int rn = 0;
        while (rn < (int)sizeof(rb) - 1) {
            int r = sceHttpReadData(req, rb + rn, sizeof(rb) - 1 - rn);
            if (r <= 0) break;
            rn += r;
        }
        rb[rn] = '\0';
        snprintf(out, cap, "status=%d %s", status, (const char *)rb);
    }
    rc = (status >= 200 && status < 300) ? 0 : status;

cleanup:
    if (req > 0)  sceHttpDeleteRequest(req);
    if (conn > 0) sceHttpDeleteConnection(conn);
    hctx_close(&c);
    scePthreadMutexUnlock(&g_hctx_mtx);
    return rc;
}

static void *worker_thread(void *arg)
{
    long wid = (long)(intptr_t)arg;
    dl_logf("=== worker#%ld started ===\n", wid);
    for (;;) {
        // 卡死看门狗：长时间无进度的下载任务自动回排队续传。
        int stalled = store_check_stalled(DL_STALL_SECONDS);
        if (stalled > 0) dl_logf("=== stalled requeue count=%d ===\n", stalled);

        task_t t;
        if (!store_find_queued_copy(&t)) { usleep(500 * 1000); continue; }

        char err[256] = {0};
        int rc = download_one(&t, err, sizeof(err));
        if (rc == 1) {
            // 用户暂停：保留已落盘分片，状态置暂停，不记错误。
            store_set_task_state(t.id, TASK_PAUSED, "");
            dl_logf("  task#%d paused by user\n", t.id);
        } else if (rc == 0) {
            if (t.install) {
                char im[256] = {0};
                int ir = installer_submit(t.path, im, sizeof(im));
                store_set_task_install(t.id, im);
                dl_logf("  task#%d install_submit ir=%d msg=%s\n", t.id, ir, im);
                if (ir == 0) store_set_task_state(t.id, TASK_INSTALLED, "");
                else         store_set_task_state(t.id, TASK_ERROR, im);
            } else {
                store_set_task_state(t.id, TASK_DONE, "");
            }
        } else {
            dl_logf("  task#%d state=error msg=%s\n", t.id, err);
            store_set_task_state(t.id, TASK_ERROR, err);
        }
        store_refresh_files();
        // v2.8 实验：任务结束后销毁 9 路常驻上下文，下个任务全新 Init，复刻进程重启清理。
        lane_ctx_recycle();
        usleep(200 * 1000);
    }
    return NULL;
}

void download_start(void)
{
    throttle_init();
    scePthreadMutexInit(&g_hctx_mtx, NULL, "hctxmtx");
    scePthreadMutexInit(&g_hash_mtx, NULL, "hashmtx");
    scePthreadMutexInit(&g_log_mtx, NULL, "logmtx");
    OrbisPthread th[DL_WORKERS];
    OrbisPthreadAttr attr;
    scePthreadAttrInit(&attr);
    scePthreadAttrSetdetachstate(&attr, ORBIS_PTHREAD_CREATE_JOINABLE);
    scePthreadAttrSetstacksize(&attr, WORKER_STACK);
    for (int i = 0; i < DL_WORKERS; ++i) {
        int crc = scePthreadCreate(&th[i], &attr, (void *)worker_thread, (void *)(intptr_t)i, "dlworker");
        dl_logf("=== download_start worker[%d] rc=0x%X ===\n", i, crc);
        // 线程起不来不致命，主循环仍可排队。
    }
    // 后台哈希线程：补算已完成任务的 SHA-256 回填，不占下载线程。
    OrbisPthread hth;
    int hcrc = scePthreadCreate(&hth, &attr, (void *)hash_thread, NULL, "dlhash");
    dl_logf("=== download_start hash_thread rc=0x%X ===\n", hcrc);
    scePthreadAttrDestroy(&attr);
}

// 保留空实现：v39 起下载路径使用独立上下文，不再依赖全局注入的 http 句柄。
void download_set_http(int http) { (void)http; }
