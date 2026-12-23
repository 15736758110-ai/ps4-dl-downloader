#include "ui.h"
#include "config.h"
#include "store.h"
#include "graphics.h"
#include "qrcodegen.h"
#include "font_data.h"
#include "log.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <ifaddrs.h>

#include <orbis/Pad.h>
#include <orbis/UserService.h>
#include <orbis/libkernel.h>

#define QR_MAX_VER 10

static Scene2D *scene = NULL;
static uint8_t  qr[qrcodegen_BUFFER_LEN_FOR_VERSION(QR_MAX_VER)];
static uint8_t  tmp[qrcodegen_BUFFER_LEN_FOR_VERSION(QR_MAX_VER)];
static int      qr_size = 0;

// 运行时探测到的本机局域网 IP 与扫码地址；取不到时回退 config.h 默认地址。
static char g_local_ip[32] = {0};
static char g_qr_url[80] = {0};

#ifdef GRAPHICS_USES_FONT
static FT_Face faceTitle = NULL;
static FT_Face faceBody  = NULL;
static FT_Face faceSmall = NULL;
#endif

// 蓝底白字主题：white 变量作背景底色，black/dark/gray 作前景文字（命名沿用旧代码）。
static Color white = {13, 27, 46};      // 深蓝背景
static Color black = {232, 241, 251};   // 主文字 / 标题（近白）
static Color dark  = {210, 224, 238};   // 正文（浅白）
static Color gray   = {147, 169, 194};  // 次要文字（灰蓝）
static Color accent = {58, 134, 255};  // 进度条填充（蓝）
static Color barBg  = {13, 17, 22};     // 进度条底槽
static Color green  = {74, 222, 128};   // 完成态绿
static Color gold   = {255, 209, 71};   // 完成高亮金

// 主循环帧计数，供完成态用时文字做脉冲/闪烁动效。
static unsigned int g_frame = 0;

// 协议同意状态机
static int          g_pad = -1;
static bool         g_agreed = false;
static int          g_focus = 0;          // 0=同意并继续, 1=不同意
static unsigned int g_prevBtns = 0;

// 界面语言：0=中文, 1=English，默认中文，切换后写文件记忆。
static int          g_lang = 0;

static const char *T(const char *zh, const char *en) { return g_lang ? en : zh; }

// ===== 本机 IP 探测 =====
// PS4 上 getifaddrs 经常枚举不到可用 IPv4（真机实测：探测失败导致二维码里写进了兜底
// 占位地址 192.168.1.100，手机扫码后连不上）。因此改成三级策略：
//   1) UDP 出口探测：对 53 端口 connect（UDP 不真发包），getsockname 读内核选定的源地址；
//   2) getifaddrs 枚举（保留原逻辑）作为兜底；
//   3) 两者都失败才用 config.h 的占位地址，并且屏幕上会明示「探测失败」。
static bool probe_ip_udp(char *out, size_t cap)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return false;
    bool ok = false;
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(53);
    if (inet_pton(AF_INET, "8.8.8.8", &dst.sin_addr) == 1) {
        if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) == 0) {
            struct sockaddr_in src;
            socklen_t sl = sizeof(src);
            memset(&src, 0, sizeof(src));
            if (getsockname(fd, (struct sockaddr *)&src, &sl) == 0) {
                uint32_t a = ntohl(src.sin_addr.s_addr);
                if (a != 0 && a != 0x7F000001 && (a >> 24) != 169) {
                    if (inet_ntop(AF_INET, &src.sin_addr, out, cap)) ok = true;
                }
            }
        }
    }
    close(fd);
    return ok;
}

static bool probe_ip_ifaddrs(char *out, size_t cap)
{
    struct ifaddrs *ifas = NULL;
    if (getifaddrs(&ifas) != 0 || !ifas) {
        boot_log("[ip] getifaddrs fail errno=%d\n", errno);
        return false;
    }
    const char *fallback = "";
    for (struct ifaddrs *ifa = ifas; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        struct sockaddr_in *si = (struct sockaddr_in *)ifa->ifa_addr;
        uint32_t a = ntohl(si->sin_addr.s_addr);
        if (a == 0 || a == 0x7F000001) continue;            // 0.0.0.0 / 回环
        if ((a >> 24) == 169) continue;                    // 169.254 链路本地
        char buf[32] = {0};
        inet_ntop(AF_INET, &si->sin_addr, buf, sizeof(buf));
        uint32_t b1 = (a >> 24) & 0xFF, b2 = (a >> 16) & 0xFF;
        bool priv = (b1 == 10) ||
                    (b1 == 172 && b2 >= 16 && b2 <= 31) ||
                    (b1 == 192 && b2 == 168);
        if (priv) { snprintf(out, cap, "%s", buf); freeifaddrs(ifas); return true; }
        if (!fallback[0]) fallback = buf;
    }
    freeifaddrs(ifas);
    if (fallback[0]) { snprintf(out, cap, "%s", fallback); return true; }
    return false;
}

// 单次探测（不重试、不 sleep），供启动期和运行期周期刷新共用。
// 返回 true 表示拿到了地址；地址变化时同步更新 g_qr_url。
static bool probe_local_ip_once(void)
{
    char addr[32] = {0};
    if (!probe_ip_udp(addr, sizeof(addr)) && !probe_ip_ifaddrs(addr, sizeof(addr))) {
        return false;
    }
    if (strcmp(addr, g_local_ip) != 0) {
        snprintf(g_local_ip, sizeof(g_local_ip), "%s", addr);
        snprintf(g_qr_url, sizeof(g_qr_url), "http://%s:%d/", g_local_ip, LISTEN_PORT);
        boot_log("[ip] local=%s qr=%s\n", g_local_ip, g_qr_url);
    }
    return true;
}

// 启动期探测：网络栈可能还没就绪，最多重试 10 次（约 3 秒）。
static void detect_local_ip(void)
{
    for (int i = 0; i < 10; ++i) {
        if (probe_local_ip_once()) return;
        usleep(300 * 1000);
    }
    snprintf(g_qr_url, sizeof(g_qr_url), "%s", DL_QR_TEXT);
    boot_log("[ip] detect failed, fallback=%s\n", DL_QR_TEXT);
}

// 按当前 g_qr_url 重新生成二维码；IP 变化时调用即可热更新码面。
static bool qr_build(void)
{
    memset(qr, 0, sizeof(qr));
    memset(tmp, 0, sizeof(tmp));
    bool ok = qrcodegen_encodeText(g_qr_url, tmp, qr,
            qrcodegen_Ecc_MEDIUM, 1, QR_MAX_VER, qrcodegen_Mask_AUTO, true);
    if (ok) {
        qr_size = qrcodegen_getSize(qr);
    } else {
        qr_size = 0;
    }
    boot_log("[qr] build ok=%d url=%s size=%d\n", (int)ok, g_qr_url, qr_size);
    return ok;
}

// 右侧文字区起始 x。
#define TX 800

// 经后端可读的诊断串（字体/手柄/协议状态），便于远程定位白屏原因。
static char g_diag[1024] = {0};

// 枚举目录条目名，逗号分隔拼进 buf；失败写 ERR:errno。
static void dir_list(const char *path, char *buf, int cap)
{
    DIR *d = opendir(path);
    if (!d) { snprintf(buf, cap, "ERR%d", errno); return; }
    int off = 0;
    struct dirent *e;
    buf[0] = 0;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        off += snprintf(buf + off, cap - off, "%s%s", off ? "," : "", e->d_name);
        if (off >= cap - 2) break;
    }
    closedir(d);
}

static void text_line(FT_Face face, int x, int y, Color fg, const char *s)
{
#ifdef GRAPHICS_USES_FONT
    if (!face || !s) return;
    scene->DrawText((char *)s, face, x, y, white, fg);
#else
    (void)face; (void)x; (void)y; (void)fg; (void)s;
#endif
}

static bool agreed_file_exists(void)
{
    struct stat st;
    return stat(DL_AGREE_FILE, &st) == 0;
}

static void save_agreed(void)
{
    int fd = open(DL_AGREE_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        const char v[2] = { '1', '\n' };
        write(fd, v, 2);
        close(fd);
    }
}

static int load_lang(void)
{
    int fd = open(DL_LANG_FILE, O_RDONLY, 0);
    if (fd < 0) return 0;
    char b[4] = { 0 };
    read(fd, b, sizeof(b) - 1);
    close(fd);
    return b[0] == '1' ? 1 : 0;
}

static void save_lang(void)
{
    int fd = open(DL_LANG_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        const char v[2] = { g_lang ? '1' : '0', '\n' };
        write(fd, v, 2);
        close(fd);
    }
}

static bool pad_init(void)
{
    if (scePadInit() != 0) return false;

    OrbisUserServiceInitializeParams param;
    param.priority = ORBIS_KERNEL_PRIO_FIFO_LOWEST;
    sceUserServiceInitialize(&param);

    int uid = -1;
    sceUserServiceGetInitialUser(&uid);
    g_pad = scePadOpen(uid, 0, 0, NULL);
    return g_pad >= 0;
}

static unsigned int pad_buttons(void)
{
    if (g_pad < 0) return 0;
    OrbisPadData d;
    if (scePadReadState(g_pad, &d) != 0) return 0;
    return d.buttons;
}

// 未同意时轮询手柄：左右切换焦点，Cross(○) 确认。
static void poll_consent(void)
{
    unsigned int btns = pad_buttons();
    unsigned int pressed = btns & ~g_prevBtns;   // 仅取新按下的沿
    g_prevBtns = btns;

    if (pressed & (ORBIS_PAD_BUTTON_LEFT | ORBIS_PAD_BUTTON_UP))   g_focus = 0;
    if (pressed & (ORBIS_PAD_BUTTON_RIGHT | ORBIS_PAD_BUTTON_DOWN)) g_focus = 1;

    if (pressed & ORBIS_PAD_BUTTON_CROSS) {
        if (g_focus == 0) {
            save_agreed();
            g_agreed = true;
        }
    }
}

// 主界面按键：Triangle(△) 切换语言并记忆；Square(□) 清空已完成下载记录。
static void poll_input(void)
{
    unsigned int btns = pad_buttons();
    unsigned int pressed = btns & ~g_prevBtns;
    g_prevBtns = btns;

    if (pressed & ORBIS_PAD_BUTTON_TRIANGLE) {
        g_lang = !g_lang;
        save_lang();
    }
    if (pressed & ORBIS_PAD_BUTTON_SQUARE) {
        store_clear_finished();
    }
}

static void draw_button(int x, int y, int w, int h, bool focus, const char *label)
{
    Color bg = focus ? black : white;
    Color fg = focus ? white : black;
    scene->DrawRectangle(x, y, w, h, bg);
    if (!focus) {
        // 非焦点描边。
        scene->DrawRectangle(x, y, w, 2, black);
        scene->DrawRectangle(x, y + h - 2, w, 2, black);
        scene->DrawRectangle(x, y, 2, h, black);
        scene->DrawRectangle(x + w - 2, y, 2, h, black);
    }
    text_line(faceBody, x + 28, y + 42, fg, label);
}

static void draw_consent(void)
{
    if (!scene) return;
    scene->FrameBufferFill(white);

    text_line(faceTitle, 360, 180, black, T("免责声明", "Disclaimer"));

    text_line(faceSmall, 360, 300, dark, T("本软件仅推荐配合 nexHEN 自制环境使用；",
        "This software is for use with the nexHEN homebrew environment;"));
    text_line(faceSmall, 360, 344, dark, T("是否使用、如何使用由您自行决定并承担相应责任，",
        "use is at your own discretion and responsibility,"));
    text_line(faceSmall, 360, 388, dark, T("作者不对任何使用后果及法律纠纷承担责任。",
        "the author assumes no liability for any consequence or dispute."));

    draw_button(360, 540, 420, 90, g_focus == 0, T("同意并继续", "Agree & Continue"));
    draw_button(860, 540, 420, 90, g_focus == 1, T("不同意", "Disagree"));

    text_line(faceSmall, 360, 700, gray, T("左右键切换，Cross 键确认", "D-pad to switch, Cross to confirm"));
    if (g_focus == 1)
        text_line(faceSmall, 360, 750, gray, T("需同意协议方可使用本软件", "You must agree to continue"));
}

static void draw_qr(void)
{
    if (!scene || qr_size <= 0) return;

    scene->FrameBufferFill(white);

    int module = 12;
    // 二维码偏左摆放，四周保留静区；上方留标题空间，下方依次排下载进度与任务记录。
    int x0 = 150;
    int y0 = 150;

    for (int y = 0; y < qr_size; ++y) {
        for (int x = 0; x < qr_size; ++x) {
            if (qrcodegen_getModule(qr, x, y)) {
                scene->DrawRectangle(x0 + x * module, y0 + y * module, module, module, black);
            }
        }
    }

    text_line(faceSmall, x0, y0 + qr_size * module + 28, gray,
        T("手机扫码进入下载器网页", "Scan to open downloader page"));

    // 地址以文字形式显示在二维码下方：扫码打不开时可直接手输核对，也便于确认探测是否正确。
    if (g_local_ip[0]) {
        text_line(faceSmall, x0, y0 + qr_size * module + 72, dark, g_qr_url);
    } else {
        text_line(faceSmall, x0, y0 + qr_size * module + 72, gold,
            T("未取到本机 IP，请在 PS4 设置→网络 查看后手输", "No local IP; check PS4 network settings"));
    }
}

static void fmt_size_local(size_t n, char *out, int cap)
{
    const char *u[4] = {"B", "KB", "MB", "GB"};
    double v = (double)n; int i = 0;
    while (v >= 1024 && i < 3) { v /= 1024.0; ++i; }
    snprintf(out, cap, "%.1f %s", v, u[i]);
}

// 时长格式化：<60 显示「xx 秒」，≥60 显示「x 分 xx 秒」。
static void fmt_elapsed_local(long long sec, char *out, int cap)
{
    if (sec < 0) sec = 0;
    if (sec < 60) {
        snprintf(out, cap, "%lld %s", sec, T("秒", "s"));
    } else {
        long long m = sec / 60, s = sec % 60;
        snprintf(out, cap, "%lld %s %lld %s", m, T("分", "min"), s, T("秒", "s"));
    }
}

// 本机界面下载进度区：显示首个进行中/排队任务的文件名、进度条、百分比与已下载/总量；
// 完成态切换为大字「下载完成」+ 总用时，用时文字做颜色呼吸/浮动动效。
static void draw_tasks_progress(void)
{
    if (!scene) return;
    int n = store_task_count();
    int idx = -1;
    task_t cur;
    memset(&cur, 0, sizeof(cur));
    for (int i = 0; i < n; ++i) {
        task_t s;
        if (store_task_at(i, &s) && (s.state == 1 || s.state == 0 || s.state == 5)) { idx = i; cur = s; break; }
    }
    if (idx < 0) {  // 没有活动任务时，取最近一条完成态展示完成动效。
        for (int i = 0; i < n; ++i) {
            task_t s;
            if (store_task_at(i, &s) && (s.state == 2 || s.state == 4)) { idx = i; cur = s; break; }
        }
    }

    int x = 150, y = 560, w = 560;
    text_line(faceBody, x, y, black, T("下载进度", "Download Progress"));

    if (idx < 0) {
        text_line(faceSmall, x, y + 42, gray, T("暂无下载任务", "No active download"));
        return;
    }

    const task_t *t = &cur;
    bool done = (t->state == 2 || t->state == 4);
    char name[48] = {0};
    snprintf(name, sizeof(name), "%s", t->name[0] ? t->name : t->url);
    if (strlen(name) > 30) name[30] = '\0';   // 截断，避免越界绘制
    text_line(faceSmall, x, y + 42, dark, name);

    if (done) {
        // 完成态：大字提示 + 总用时。用时文字仅做金/绿颜色呼吸，不做上下浮动——
        // 字形按基线向上冒，浮动/上移会压住上方文件名或下方任务记录。
        char dur[32] = {0};
        fmt_elapsed_local(t->finish_sec, dur, sizeof(dur));
        char finish[64] = {0};
        snprintf(finish, sizeof(finish), "%s", T("下载完成！", "Done!"));

        bool pulse = (g_frame / 15) % 2 == 0;
        Color pulseCol = pulse ? gold : green;

        text_line(faceTitle, x, y + 100, green, finish);
        char durLine[64] = {0};
        snprintf(durLine, sizeof(durLine), "%s %s", T("用时", "took"), dur);
        text_line(faceBody, x, y + 146, pulseCol, durLine);
        return;
    }

    char meta[128] = {0};
    if (t->size > 0) {
        int pct = (int)(t->done_bytes * 100 / t->size);
        if (pct < 0) pct = 0; if (pct > 100) pct = 100;
        char db[24], sb[24];
        fmt_size_local(t->done_bytes, db, sizeof(db));
        fmt_size_local(t->size, sb, sizeof(sb));
        const char *st = (t->state == 1) ? T("下载中", "Downloading")
                       : (t->state == 5) ? T("已暂停", "Paused")
                       : T("排队中", "Queued");
        snprintf(meta, sizeof(meta), "%s · %d%%  %s / %s", st, pct, db, sb);
    } else {
        snprintf(meta, sizeof(meta), "%s", T("排队中…", "Queued…"));
    }
    text_line(faceSmall, x, y + 72, gray, meta);

    int by = y + 102, bh = 20;
    scene->DrawRectangle(x, by, w, bh, barBg);
    if (t->size > 0) {
        long long fw = (long long)w * (long long)t->done_bytes / (long long)t->size;
        if (fw < 0) fw = 0; if (fw > w) fw = w;
        scene->DrawRectangle(x, by, (int)fw, bh, accent);
    }

    // 下载中：进度条下方走表显示已用时长。
    if (t->state == 1 && t->start_ts > 0) {
        long long now = (long long)time(NULL);
        long long el = now - t->start_ts;
        if (el < 0) el = 0;
        char elLine[48] = {0};
        char dur[32] = {0};
        fmt_elapsed_local(el, dur, sizeof(dur));
        snprintf(elLine, sizeof(elLine), "%s %s", T("已用", "elapsed"), dur);
        text_line(faceSmall, x, y + 146, gray, elLine);
    }
}

static const char *task_state_text(int st)
{
    switch (st) {
        case 0: return T("排队", "Queued");
        case 1: return T("下载中", "DL");
        case 2: return T("完成", "Done");
        case 3: return T("错误", "Err");
        case 4: return T("已安装", "Inst");
        case 5: return T("已暂停", "Paused");
        default: return "?";
    }
}

// 本机任务记录列表：倒序展示最近 3 条任务（状态 / 名称 / 大小）。
static void draw_task_list(void)
{
    if (!scene) return;
    int n = store_task_count();
    int x = 150, y = 734;
    text_line(faceBody, x, y, black, T("任务记录", "Tasks"));

    if (n == 0) {
        text_line(faceSmall, x, y + 46, gray, T("暂无记录", "No records"));
        return;
    }

    int shown = 0;
    for (int i = n - 1; i >= 0 && shown < 3; --i) {
        task_t s;
        if (!store_task_at(i, &s)) continue;
        const task_t *t = &s;
        char nm[40];
        snprintf(nm, sizeof(nm), "%s", t->name[0] ? t->name : t->url);
        if (strlen(nm) > 24) nm[24] = '\0';
        char sz[24];
        fmt_size_local(t->size, sz, sizeof(sz));
        char line[96];
        snprintf(line, sizeof(line), "[%s] %s  %s", task_state_text(t->state), nm, sz);
        text_line(faceSmall, x, y + 46 + shown * 38, dark, line);
        ++shown;
    }
    text_line(faceSmall, x, y + 46 + shown * 38 + 14, gray,
        T("□ 方块键：清空已完成记录", "□ Square: clear finished"));
}

static void draw_info(void)
{
    if (!scene) return;

    text_line(faceTitle, TX, 120, black, T(DL_APP_NAME, DL_APP_NAME_EN));

    // 语言切换提示放在标题正下方最显眼位置，近白粗体；显示当前语言。
    text_line(faceBody, TX, 176, black,
        g_lang
        ? T("△ 三角键切换语言：English", "△ Triangle to switch: English")
        : T("△ 三角键切换语言：中文 / English", "△ Triangle to switch: 中文 / English"));

    char verLabel[32];
    snprintf(verLabel, sizeof(verLabel), "V%s %s", DL_VERSION, DL_BUILD_LABEL);
    text_line(faceBody,  TX, 224, dark, verLabel);
    text_line(faceBody,  TX, 270, dark,  T("开发者：龙先生", "Author: Long Xiansheng"));

    text_line(faceBody,  TX, 326, black, T("软件特点", "Features"));
    text_line(faceSmall, TX, 364, dark, T("手机网页推送链接，PS4 本机下载",
        "Send links from phone; PS4 downloads locally"));
    text_line(faceSmall, TX, 402, dark, T("完成一键直装，自动入安装队列",
        "One-click install; auto-queued after download"));
    text_line(faceSmall, TX, 440, dark, T("九路分片并发，整包 SHA-256 校验",
        "9-way segmented download, SHA-256 verify"));

    text_line(faceBody,  TX, 486, black, T("使用说明", "Steps"));
    text_line(faceSmall, TX, 524, dark, T("1. 手机与 PS4 连接同一局域网",
        "1. Connect phone and PS4 to the same LAN"));
    text_line(faceSmall, TX, 562, dark, T("2. 扫左侧二维码进入网页",
        "2. Scan the QR code to open the page"));
    text_line(faceSmall, TX, 600, dark, T("3. 推送链接下载，完成后点安装入队",
        "3. Push link to download; tap install to queue"));
    text_line(faceSmall, TX, 638, dark, T("4. 下载慢时，退出软件再进一次继续下载",
        "4. If slow, restart the app to resume"));

    text_line(faceBody,  TX, 682, black, T("权限说明", "Permissions"));
    text_line(faceSmall, TX, 720, dark, T("改名/删除需 nexHEN 解除沙箱，可点权限探测查看",
        "Rename/delete need nexHEN sandbox unlock; probe in page"));
    text_line(faceSmall, TX, 758, gray, "nexHEN: github.com/ItsJokerZz/nexHEN/releases");

    text_line(faceBody,  TX, 806, black, T("免责声明", "Disclaimer"));
    text_line(faceSmall, TX, 844, gray, T("仅配合 nexHEN 自制环境使用",
        "For nexHEN homebrew use only"));
    text_line(faceSmall, TX, 882, gray, T("用途与后果由使用者自行承担",
        "Use at your own discretion and responsibility."));
}

bool ui_init(void)
{
    boot_log("[boot] ui_init enter\n");
    detect_local_ip();
    scene = new Scene2D(DL_FRAME_W, DL_FRAME_H, DL_FRAME_DEPTH);
    if (!scene) { boot_log("[boot] scene new NULL\n"); return false; }
    bool ir = scene->Init(0xC000000, 2);
    boot_log("[boot] scene Init rc=%d\n", (int)ir);
    if (!ir) {
        fprintf(stderr, "ui init fail\n");
        return false;
    }

#ifdef GRAPHICS_USES_FONT
    bool ftT = scene->InitFont(&faceTitle, 54);
    boot_log("[boot] font title rc=%d\n", (int)ftT);
    if (!ftT) {
        fprintf(stderr, "font title fail\n");
        faceTitle = NULL;
    }
    bool ftB = scene->InitFont(&faceBody, 36);
    boot_log("[boot] font body rc=%d\n", (int)ftB);
    if (!ftB) {
        fprintf(stderr, "font body fail\n");
        faceBody = NULL;
    }
    bool ftS = scene->InitFont(&faceSmall, 30);
    boot_log("[boot] font small rc=%d\n", (int)ftS);
    if (!ftS) {
        fprintf(stderr, "font small fail\n");
        faceSmall = NULL;
    }
#endif

    if (!qr_build()) { fprintf(stderr, "qr encode fail\n"); return false; }

    g_agreed = agreed_file_exists();
    g_lang = load_lang();
    bool padok = pad_init();
    boot_log("[boot] pad_init rc=%d\n", (int)padok);
    if (!padok) fprintf(stderr, "pad init fail\n");

    // 记录内嵌字体加载结果、各 face 与手柄状态，供 /api/diag 远程读取。
    char app0[160] = {0}, assets[160] = {0}, fonts[160] = {0};
    dir_list("/app0", app0, sizeof(app0));
    dir_list("/app0/assets", assets, sizeof(assets));
    dir_list("/app0/assets/fonts", fonts, sizeof(fonts));

    snprintf(g_diag, sizeof(g_diag),
        "{\"version\":\"%s\","
        "\"font_mem\":%d,"
        "\"font_title\":%d,\"font_body\":%d,\"font_small\":%d,"
        "\"pad\":%d,\"agree_file\":%d,"
        "\"ip\":\"%s\",\"qr\":\"%s\","
        "\"app0\":\"%s\",\"app0/assets\":\"%s\",\"app0/assets/fonts\":\"%s\"}",
        DL_VERSION, DL_FONT_SIZE,
        faceTitle ? 1 : 0, faceBody ? 1 : 0, faceSmall ? 1 : 0,
        g_pad >= 0 ? 1 : 0, g_agreed ? 1 : 0,
        g_local_ip, g_qr_url,
        app0, assets, fonts);
    boot_log("[boot] ui_init ok return\n");
    return true;
}

void ui_loop(void)
{
    if (!scene) return;
    int frame = 0;
    boot_log("[loop] enter\n");
    for (;;) {
        bool trace = frame < 3;
        // 每约 5 秒重探一次本机 IP（60fps 下 300 帧）：PS4 重连网络换了地址时，
        // 二维码跟着刷新，避免码里留着旧地址导致手机怎么都打不开。
        if (frame > 0 && (frame % 300) == 0) {
            char before[80];
            snprintf(before, sizeof(before), "%s", g_qr_url);
            if (probe_local_ip_once() && strcmp(before, g_qr_url) != 0) {
                qr_build();
            }
        }
        if (trace) boot_log("[loop] frame=%d draw begin\n", frame);
        if (!g_agreed) {
            poll_consent();
            draw_consent();
        } else {
            poll_input();
            draw_qr();
            draw_info();
            draw_tasks_progress();
            draw_task_list();
        }
        if (trace) boot_log("[loop] frame=%d draw done\n", frame);
        scene->SubmitFlip(frame);
        if (trace) boot_log("[loop] frame=%d flip submitted\n", frame);
        scene->FrameWait(frame);
        if (trace) boot_log("[loop] frame=%d wait done\n", frame);
        scene->FrameBufferSwap();
        if (trace) boot_log("[loop] frame=%d swap done\n", frame);
        frame++;
        g_frame = (unsigned int)frame;
    }
}

const char *ui_diag_json(void)
{
    return g_diag[0] ? g_diag : "{\"font_file\":-1}";
}
