#include "store.h"
#include "log.h"
#include "download.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <time.h>

#include <orbis/Net.h>
#include <orbis/libkernel.h>

static int g_last_errno = 0;
int store_last_errno(void) { return g_last_errno; }

static task_t  g_tasks[DL_MAX_TASKS];
static file_t  g_files[DL_MAX_FILES];
static int     g_task_n = 0;
static int     g_file_n = 0;
static int     g_next_id = 1;
static OrbisPthreadMutex g_mtx;

// ---------------------------------------------------------------------------
// 持久化：任务表落盘 JSON，崩溃/重启后读回重建。进度不落盘（高频写），
// 恢复时按磁盘 .part 临时文件大小校正已下载字节。
// ---------------------------------------------------------------------------

// 极简 JSON 取值辅助：仅用于回读本模块写出的任务记录。
static const char *js_after_key(const char *obj, const char *key)
{
    char pat[40];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(obj, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p == ' ' || *p == ':') ++p;
    return p;
}

static void js_get_str(const char *obj, const char *key, char *out, size_t cap)
{
    if (!out || cap == 0) return;
    out[0] = '\0';
    const char *p = js_after_key(obj, key);
    if (!p || *p != '"') return;
    ++p;
    size_t o = 0;
    for (; *p && *p != '"' && o + 1 < cap; ++p) {
        char c = *p;
        if (c == '\\' && *(p + 1)) {
            ++p;
            char n = *p;
            if (n == 'n') out[o++] = '\n';
            else if (n == '"') out[o++] = '"';
            else if (n == '\\') out[o++] = '\\';
            else out[o++] = n;
        } else {
            out[o++] = c;
        }
    }
    out[o] = '\0';
}

static long long js_get_int(const char *obj, const char *key, long long def)
{
    const char *p = js_after_key(obj, key);
    if (!p) return def;
    return strtoll(p, NULL, 10);
}

static bool js_get_bool(const char *obj, const char *key, bool def)
{
    const char *p = js_after_key(obj, key);
    if (!p) return def;
    return strncmp(p, "true", 4) == 0;
}

static void esc_json(char *dst, size_t cap, const char *src)
{
    size_t o = 0;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    for (const char *p = src; *p && o + 1 < cap; ++p) {
        char c = *p;
        if (c == '"' || c == '\\') {
            if (o + 2 < cap) { dst[o++] = '\\'; dst[o++] = c; }
        } else if (c == '\n') {
            if (o + 2 < cap) { dst[o++] = '\\'; dst[o++] = 'n'; }
        } else {
            dst[o++] = c;
        }
    }
    dst[o] = '\0';
}

// 持久化用逐行 JSON：每行一个任务对象，读回按行解析，避免数组内重复 key 误匹配。
static void tasks_persist_lines(char *out, size_t cap)
{
    size_t o = 0;
    if (!out || cap == 0) return;
    for (int i = 0; i < g_task_n; ++i) {
        task_t *t = &g_tasks[i];
        char u[512], n[256], h[65], e[256], im[256], p[512];
        esc_json(u, sizeof(u), t->url);
        esc_json(n, sizeof(n), t->name);
        esc_json(h, sizeof(h), t->sha256);
        esc_json(e, sizeof(e), t->err);
        esc_json(im, sizeof(im), t->install_msg);
        esc_json(p, sizeof(p), t->path);
        if (o) o += snprintf(out + o, cap - o, "\n");
        o += snprintf(out + o, cap - o,
            "{\"id\":%d,\"url\":\"%s\",\"name\":\"%s\",\"state\":%d,\"size\":%zu,"
            "\"done\":%zu,\"sha256\":\"%s\",\"err\":\"%s\",\"install\":%s,"
            "\"install_msg\":\"%s\",\"path\":\"%s\"}",
            t->id, u, n, t->state, t->size, t->done_bytes, h, e,
            t->install ? "true" : "false", im, p);
    }
    out[o] = '\0';
}

// 落盘：先写临时文件再 rename，避免半截损坏。
static void persist(void)
{
    char buf[64 * 1024];
    scePthreadMutexLock(&g_mtx);
    tasks_persist_lines(buf, sizeof(buf));
    scePthreadMutexUnlock(&g_mtx);

    FILE *f = fopen(DL_TASKS_TMP, "w");
    if (!f) return;
    fputs(buf, f);
    fflush(f);
    fclose(f);
    rename(DL_TASKS_TMP, DL_TASKS_FILE);
}

// 取任务对应的成品路径与 .part 临时路径（path 为空时按目录/name 拼）。
static void task_paths(const task_t *t, char *final, size_t fcap, char *part, size_t pcap)
{
    const char *fn = t->name[0] ? t->name : "download.bin";
    if (t->path[0]) {
        snprintf(final, fcap, "%s", t->path);
    } else {
        snprintf(final, fcap, "%s/%s", DL_DOWNLOAD_DIR, fn);
    }
    snprintf(part, pcap, "%s.part", final);
}

// 成品路径对应的 .part 分片与 .meta 记录路径。
static void part_meta_paths(const char *final, char *part, size_t pcap,
                            char *meta, size_t mcap)
{
    snprintf(part, pcap, "%s.part", final);
    snprintf(meta, mcap, "%s.part.meta", final);
}

// 删除成品后连带清掉残留分片与断点记录，避免孤儿 part 被下次同名任务误续传。
static void unlink_part_meta(const char *final)
{
    if (!final || !final[0]) return;
    char part[600], meta[620];
    part_meta_paths(final, part, sizeof(part), meta, sizeof(meta));
    unlink(part);
    unlink(meta);
}

// 读分片 meta（part.meta）各路已下载字节求和；meta 缺失/无效返回 -1。
// 稀疏 .part 的 st_size 是最高偏移含空穴，偏大，故优先用 meta 各路 written。
static long long meta_resume_bytes(const char *part)
{
    char mp[620];
    snprintf(mp, sizeof(mp), "%s.meta", part);
    FILE *m = fopen(mp, "r");
    if (!m) return -1;
    char buf[1024];
    size_t rd = fread(buf, 1, sizeof(buf) - 1, m);
    fclose(m);
    if (rd == 0) return -1;
    buf[rd] = '\0';
    if (strncmp(buf, "dlmeta1;", 8) != 0) return -1;
    long long sum = 0;
    const char *p = buf;
    while ((p = strchr(p, 'w')) != NULL) {
        int idx = 0; long long w = 0;
        if (sscanf(p, "w%d=%lld", &idx, &w) == 2 && w > 0) sum += w;
        p++;
    }
    return sum > 0 ? sum : -1;
}

void store_restore(void)
{
    FILE *f = fopen(DL_TASKS_FILE, "r");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 256 * 1024) { fclose(f); return; }
    char *data = (char *)malloc((size_t)sz + 1);
    if (!data) { fclose(f); return; }
    size_t rd = fread(data, 1, (size_t)sz, f);
    data[rd] = '\0';
    fclose(f);

    scePthreadMutexLock(&g_mtx);

    // 逐行解析：每行一个任务对象。
    char *line = data;
    char *nl;
    while (1) {
        nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (line[0] == '{') {
            if (g_task_n < DL_MAX_TASKS) {
                task_t *t = &g_tasks[g_task_n];
                memset(t, 0, sizeof(*t));
                char u[512], n[256], h[65], e[256], im[256], path[512];
                js_get_str(line, "url", u, sizeof(u));
                js_get_str(line, "name", n, sizeof(n));
                js_get_str(line, "sha256", h, sizeof(h));
                js_get_str(line, "err", e, sizeof(e));
                js_get_str(line, "install_msg", im, sizeof(im));
                js_get_str(line, "path", path, sizeof(path));
                long long id = js_get_int(line, "id", 0);
                int state = (int)js_get_int(line, "state", TASK_QUEUED);
                t->size = (size_t)js_get_int(line, "size", 0);
                t->done_bytes = (size_t)js_get_int(line, "done", 0);
                t->install = js_get_bool(line, "install", false);
                snprintf(t->url, sizeof(t->url), "%s", u);
                snprintf(t->name, sizeof(t->name), "%s", n);
                snprintf(t->sha256, sizeof(t->sha256), "%s", h);
                snprintf(t->err, sizeof(t->err), "%s", e);
                snprintf(t->install_msg, sizeof(t->install_msg), "%s", im);
                snprintf(t->path, sizeof(t->path), "%s", path);
                t->id = (int)id;
                // 启动后不自动续下旧记录：除已完成/已安装外，未完成任务统一置暂停，
                // 等用户在界面手动点“继续”才回排队下载；下载线程不会自动捞暂停态。
                if (state != TASK_DONE && state != TASK_INSTALLED) state = TASK_PAUSED;
                t->state = state;
                if (t->id >= g_next_id) g_next_id = t->id + 1;
                g_task_n++;
            }
        }
        if (!nl) break;
        line = nl + 1;
    }
    scePthreadMutexUnlock(&g_mtx);
    free(data);

    // 成品缺失的已完成任务降回排队；按 .part 大小校正未完成任务的进度。
    scePthreadMutexLock(&g_mtx);
    for (int i = 0; i < g_task_n; ++i) {
        task_t *t = &g_tasks[i];
        char final[512], part[600];
        task_paths(t, final, sizeof(final), part, sizeof(part));

        struct stat fst;
        bool final_exists = (stat(final, &fst) == 0);
        if ((t->state == TASK_DONE || t->state == TASK_INSTALLED) && !final_exists) {
            // 成品已不在：不自动重下，置暂停等用户手动继续。
            t->state = TASK_PAUSED;
            t->err[0] = '\0';
        }
        if (t->state == TASK_QUEUED || t->state == TASK_ERROR || t->state == TASK_PAUSED) {
            struct stat pst;
            if (stat(part, &pst) == 0) {
                // 优先按 meta 各路已下载量求和；meta 缺失/无效再退回分片大小估算。
                long long meta_done = meta_resume_bytes(part);
                if (meta_done >= 0) t->done_bytes = (size_t)meta_done;
                else               t->done_bytes = (size_t)pst.st_size;
                // size 保留上次记录；为 0 表示源站未给总大小（未知），不凑成已下载字节，避免重启后假满。
            }
        }
    }
    scePthreadMutexUnlock(&g_mtx);
}

// 扫描下载目录里无任务记录的孤儿 .part 残留：缺 url 无法自动入队，仅在启动日志留痕，
// 供排障核对；不自动删除，避免误删用户想保留的分片。
static void scan_orphan_parts(void)
{
    DIR *d = opendir(DL_DOWNLOAD_DIR);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        size_t nl = strlen(ent->d_name);
        if (nl < 5 || strcmp(ent->d_name + nl - 5, ".part") != 0) continue;
        // 成品名：去掉 ".part" 后缀。
        char final_name[256];
        size_t fn = nl - 5;
        if (fn >= sizeof(final_name)) fn = sizeof(final_name) - 1;
        memcpy(final_name, ent->d_name, fn);
        final_name[fn] = '\0';
        bool known = false;
        scePthreadMutexLock(&g_mtx);
        for (int i = 0; i < g_task_n; ++i) {
            if (strcmp(g_tasks[i].name, final_name) == 0) { known = true; break; }
        }
        scePthreadMutexUnlock(&g_mtx);
        if (!known) {
            char p[512];
            snprintf(p, sizeof(p), "%s/%s", DL_DOWNLOAD_DIR, ent->d_name);
            struct stat ps;
            long long sz = stat(p, &ps) == 0 ? (long long)ps.st_size : -1;
            boot_log("[restore] orphan part=%s size=%lld (no task record)\n", ent->d_name, sz);
        }
    }
    closedir(d);
}

void store_init(void)
{
    int mrc = scePthreadMutexInit(&g_mtx, NULL, "storemtx");
    boot_log("[boot] store mutex init rc=%d\n", mrc);
    memset(g_tasks, 0, sizeof(g_tasks));
    memset(g_files, 0, sizeof(g_files));
    mkdir(DL_DOWNLOAD_DIR, 0755);
    store_restore();
    scan_orphan_parts();
    // 启动时先扫一次下载目录，避免文件列表为空（旧文件已在磁盘上）。
    store_refresh_files();
}

int store_active_task_by_url(const char *url)
{
    const char *u = url ? url : "";
    int found = -1;
    scePthreadMutexLock(&g_mtx);
    for (int i = 0; i < g_task_n; ++i) {
        int st = g_tasks[i].state;
        if ((st == TASK_QUEUED || st == TASK_DOWNLOADING || st == TASK_PAUSED) &&
            strcmp(g_tasks[i].url, u) == 0) {
            found = g_tasks[i].id;
            break;
        }
    }
    scePthreadMutexUnlock(&g_mtx);
    return found;
}

int store_add_task(const char *url, const char *name, bool install)
{
    int id = -1;
    const char *u = url ? url : "";
    scePthreadMutexLock(&g_mtx);
    // 去重：同一 url 已在排队/下载中/暂停，不重复入队，返回已有任务 id。
    for (int i = 0; i < g_task_n; ++i) {
        int st = g_tasks[i].state;
        if ((st == TASK_QUEUED || st == TASK_DOWNLOADING || st == TASK_PAUSED) &&
            strcmp(g_tasks[i].url, u) == 0) {
            id = g_tasks[i].id;
            break;
        }
    }
    if (id < 0 && g_task_n < DL_MAX_TASKS) {
        task_t *t = &g_tasks[g_task_n++];
        memset(t, 0, sizeof(*t));
        t->id = g_next_id++;
        t->state = TASK_QUEUED;
        t->install = install;
        t->last_tick = (long long)time(NULL);
        snprintf(t->url, sizeof(t->url), "%s", u);
        char clean_name[256];
        sanitize_name(name, u, clean_name, sizeof(clean_name));
        snprintf(t->name, sizeof(t->name), "%s", clean_name);
        id = t->id;
    }
    scePthreadMutexUnlock(&g_mtx);
    if (id >= 0) persist();
    return id;
}

static task_t *find_task(int id)
{
    for (int i = 0; i < g_task_n; ++i)
        if (g_tasks[i].id == id) return &g_tasks[i];
    return NULL;
}

void store_set_task_state(int id, int state, const char *err)
{
    scePthreadMutexLock(&g_mtx);
    task_t *t = find_task(id);
    if (t) {
        // 从下载中转完成/已安装：固化本次总用时，供完成态动效展示。
        if (t->state == TASK_DOWNLOADING &&
            (state == TASK_DONE || state == TASK_INSTALLED) && t->start_ts > 0) {
            long long now = (long long)time(NULL);
            long long used = now - t->start_ts;
            t->finish_sec = used > 0 ? used : 0;
        }
        t->state = state;
        if (err) snprintf(t->err, sizeof(t->err), "%s", err);
    }
    scePthreadMutexUnlock(&g_mtx);
    persist();
}

void store_set_task_progress(int id, size_t done, size_t size)
{
    scePthreadMutexLock(&g_mtx);
    task_t *t = find_task(id);
    if (t) {
        t->done_bytes = done;
        t->size = size;
        t->last_tick = (long long)time(NULL);
    }
    scePthreadMutexUnlock(&g_mtx);
}

int store_task_state(int id)
{
    int st = -1;
    scePthreadMutexLock(&g_mtx);
    task_t *t = find_task(id);
    if (t) st = t->state;
    scePthreadMutexUnlock(&g_mtx);
    return st;
}

bool store_pause_task(int id)
{
    bool ok = false;
    scePthreadMutexLock(&g_mtx);
    task_t *t = find_task(id);
    // 仅排队/下载中/暂停态可暂停；下载中由下载线程在当前块返回后自行落到 PAUSED。
    if (t && (t->state == TASK_QUEUED || t->state == TASK_DOWNLOADING || t->state == TASK_PAUSED)) {
        t->state = TASK_PAUSED;
        t->err[0] = '\0';
        ok = true;
    }
    scePthreadMutexUnlock(&g_mtx);
    if (ok) persist();
    return ok;
}

bool store_resume_task(int id)
{
    bool ok = false;
    scePthreadMutexLock(&g_mtx);
    task_t *t = find_task(id);
    if (t && t->state == TASK_PAUSED) {
        t->state = TASK_QUEUED;
        t->err[0] = '\0';
        t->last_tick = (long long)time(NULL);
        ok = true;
    }
    scePthreadMutexUnlock(&g_mtx);
    if (ok) persist();
    return ok;
}

int store_check_stalled(int timeout)
{
    long long now = (long long)time(NULL);
    int n = 0;
    scePthreadMutexLock(&g_mtx);
    for (int i = 0; i < g_task_n; ++i) {
        task_t *t = &g_tasks[i];
        if (t->state == TASK_DOWNLOADING) {
            if (t->last_tick == 0) t->last_tick = now;
            if (now - t->last_tick > timeout) {
                t->state = TASK_QUEUED;
                snprintf(t->err, sizeof(t->err), "下载超时，已自动重新排队");
                n++;
            }
        }
    }
    scePthreadMutexUnlock(&g_mtx);
    if (n > 0) persist();
    return n;
}

void store_set_task_hash(int id, const char *hex)
{
    scePthreadMutexLock(&g_mtx);
    task_t *t = find_task(id);
    if (t && hex) snprintf(t->sha256, sizeof(t->sha256), "%s", hex);
    scePthreadMutexUnlock(&g_mtx);
    persist();
}

void store_set_task_install(int id, const char *msg)
{
    scePthreadMutexLock(&g_mtx);
    task_t *t = find_task(id);
    if (t) {
        if (msg) snprintf(t->install_msg, sizeof(t->install_msg), "%s", msg);
    }
    scePthreadMutexUnlock(&g_mtx);
    persist();
}

void store_set_task_path(int id, const char *path)
{
    scePthreadMutexLock(&g_mtx);
    task_t *t = find_task(id);
    if (t && path) snprintf(t->path, sizeof(t->path), "%s", path);
    scePthreadMutexUnlock(&g_mtx);
    persist();
}

bool store_find_queued_copy(task_t *out)
{
    if (!out) return false;
    bool got = false;
    scePthreadMutexLock(&g_mtx);
    for (int i = 0; i < g_task_n; ++i) {
        if (g_tasks[i].state == TASK_QUEUED) {
            g_tasks[i].state = TASK_DOWNLOADING;
            g_tasks[i].start_ts = (long long)time(NULL);  // 新一轮下载开始，前端读秒计时
            *out = g_tasks[i];
            got = true;
            break;
        }
    }
    scePthreadMutexUnlock(&g_mtx);
    return got;
}

int store_task_count(void)
{
    scePthreadMutexLock(&g_mtx);
    int n = g_task_n;
    scePthreadMutexUnlock(&g_mtx);
    return n;
}

bool store_task_at(int i, task_t *out)
{
    if (!out) return false;
    bool ok = false;
    scePthreadMutexLock(&g_mtx);
    if (i >= 0 && i < g_task_n) {
        *out = g_tasks[i];
        ok = true;
    }
    scePthreadMutexUnlock(&g_mtx);
    return ok;
}

void store_refresh_files(void)
{
    DIR *d = opendir(DL_DOWNLOAD_DIR);
    scePthreadMutexLock(&g_mtx);
    g_file_n = 0;
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL && g_file_n < DL_MAX_FILES) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            // 隐藏标记文件（.dl_agreed/.dl_lang）与下载临时分片（.part）不进文件列表。
            if (ent->d_name[0] == '.') continue;
            size_t nl = strlen(ent->d_name);
            if (nl >= 5 && strcmp(ent->d_name + nl - 5, ".part") == 0) continue;
            char path[512];
            snprintf(path, sizeof(path), "%s/%s", DL_DOWNLOAD_DIR, ent->d_name);
            struct stat st;
            if (stat(path, &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) continue;
            file_t *f = &g_files[g_file_n++];
            memset(f, 0, sizeof(*f));
            snprintf(f->name, sizeof(f->name), "%s", ent->d_name);
            snprintf(f->path, sizeof(f->path), "%s", path);
            f->size = (size_t)st.st_size;
            f->mtime = (long long)st.st_mtime;
        }
        closedir(d);
    }
    // 按修改时间降序：最新下载的排最前。
    for (int a = 0; a < g_file_n - 1; ++a) {
        for (int b = a + 1; b < g_file_n; ++b) {
            if (g_files[b].mtime > g_files[a].mtime) {
                file_t tmp = g_files[a];
                g_files[a] = g_files[b];
                g_files[b] = tmp;
            }
        }
    }
    scePthreadMutexUnlock(&g_mtx);
}

bool store_delete_file(const char *path)
{
    if (!path || !path[0]) { g_last_errno = EINVAL; return false; }
    struct stat st;
    if (stat(path, &st) != 0) { g_last_errno = errno; printf("[del] 路径不存在 %s errno=%d", path, g_last_errno); return false; }
    if (unlink(path) != 0) {
        g_last_errno = errno;
        printf("[del] 删除失败 %s errno=%d", path, g_last_errno);
        return false;
    }
    unlink_part_meta(path);   // 连带清掉残留分片与断点记录
    g_last_errno = 0;
    store_refresh_files();
    return true;
}

bool store_delete_task(int id)
{
    bool ok = false;
    char part_path[600] = {0};
    scePthreadMutexLock(&g_mtx);
    for (int i = 0; i < g_task_n; ++i) {
        if (g_tasks[i].id == id) {
            // 下载中的任务不允许删，避免下载线程操作野指针。
            if (g_tasks[i].state == TASK_DOWNLOADING) { ok = false; break; }
            snprintf(part_path, sizeof(part_path), "%s", g_tasks[i].path);
            for (int j = i; j < g_task_n - 1; ++j) g_tasks[j] = g_tasks[j + 1];
            g_task_n--;
            ok = true;
            break;
        }
    }
    scePthreadMutexUnlock(&g_mtx);
    if (ok) unlink_part_meta(part_path);   // 连带清掉残留分片与断点记录
    if (ok) persist();
    return ok;
}

int store_clear_finished(void)
{
    int removed = 0;
    char removed_paths[DL_MAX_TASKS][600];
    int rn = 0;
    scePthreadMutexLock(&g_mtx);
    int w = 0;
    for (int i = 0; i < g_task_n; ++i) {
        int st = g_tasks[i].state;
        if (st == TASK_DOWNLOADING || st == TASK_QUEUED) {
            g_tasks[w++] = g_tasks[i];
        } else {
            if (rn < DL_MAX_TASKS)
                snprintf(removed_paths[rn++], sizeof(removed_paths[0]), "%s", g_tasks[i].path);
            removed++;
        }
    }
    g_task_n = w;
    scePthreadMutexUnlock(&g_mtx);
    for (int k = 0; k < rn; ++k) unlink_part_meta(removed_paths[k]);
    persist();
    return removed;
}

bool store_retry_task(int id)
{
    bool ok = false;
    scePthreadMutexLock(&g_mtx);
    for (int i = 0; i < g_task_n; ++i) {
        if (g_tasks[i].id == id) {
            if (g_tasks[i].state == TASK_DOWNLOADING) break;  // 下载中不可重置
            g_tasks[i].state = TASK_QUEUED;
            g_tasks[i].err[0] = '\0';
            g_tasks[i].install_msg[0] = '\0';
            ok = true;
            break;
        }
    }
    scePthreadMutexUnlock(&g_mtx);
    if (ok) persist();
    return ok;
}

// 按文件名在任务表中回填哈希（下载完成时已算出 SHA-256）。
static const char *lookup_task_hash(const char *name, const char *path)
{
    for (int i = 0; i < g_task_n; ++i) {
        task_t *t = &g_tasks[i];
        if (t->sha256[0] && name[0] && strcmp(t->name, name) == 0) return t->sha256;
        if (t->sha256[0] && path[0] && strcmp(t->path, path) == 0) return t->sha256;
    }
    return "";
}

bool store_rename_file(const char *path, const char *newname)
{
    if (!path || !newname || !newname[0]) { g_last_errno = EINVAL; return false; }
    // 安全校验：源必须在下载目录内
    if (strncmp(path, DL_DOWNLOAD_DIR, strlen(DL_DOWNLOAD_DIR)) != 0) { g_last_errno = EINVAL; printf("[ren] 越界路径 %s", path); return false; }
    // 清洗新名：去掉路径分隔符与非法字符，禁止 ..
    char clean[256];
    size_t co = 0;
    for (const char *p = newname; *p && co + 1 < sizeof(clean); ++p) {
        char c = *p;
        if (c == '/' || c == '\\' || c == ':' || c == '?' || c == '*' ||
            c == '"' || c == '<' || c == '>' || c == '|' ||
            (unsigned char)c < 32) continue;
        clean[co++] = c;
    }
    clean[co] = '\0';
    if (clean[0] == '\0' || strcmp(clean, "..") == 0) { g_last_errno = EINVAL; printf("[ren] 非法文件名 %s", newname); return false; }
    struct stat st;
    if (stat(path, &st) != 0) { g_last_errno = errno; printf("[ren] 路径不存在 %s errno=%d", path, g_last_errno); return false; }
    char newpath[512];
    snprintf(newpath, sizeof(newpath), "%s/%s", DL_DOWNLOAD_DIR, clean);
    if (rename(path, newpath) != 0) {
        g_last_errno = errno;
        printf("[ren] 重命名失败 %s -> %s errno=%d", path, newpath, g_last_errno);
        return false;
    }
    g_last_errno = 0;
    store_refresh_files();
    return true;
}

// 安全追加：snprintf 截断时把偏移钳制在缓冲内，防止越界写出非法 JSON。
#define JS_APPEND(...) do { \
    if (o + 1 < cap) { \
        int _w = snprintf(out + o, cap - o, __VA_ARGS__); \
        if (_w < 0) _w = 0; \
        o += (size_t)_w; \
        if (o > cap - 2) o = cap - 2; \
    } \
} while (0)

void store_tasks_json(char *out, size_t cap)
{
    size_t o = 0;
    if (!out || cap == 0) return;
    JS_APPEND("{\"tasks\":[");
    long long now = (long long)time(NULL);
    scePthreadMutexLock(&g_mtx);
    for (int i = g_task_n - 1; i >= 0; --i) {
        task_t *t = &g_tasks[i];
        char u[512], n[256], h[65], e[256], im[256], p[512];
        esc_json(u, sizeof(u), t->url);
        esc_json(n, sizeof(n), t->name);
        esc_json(h, sizeof(h), t->sha256);
        esc_json(e, sizeof(e), t->err);
        esc_json(im, sizeof(im), t->install_msg);
        esc_json(p, sizeof(p), t->path);
        // 已用秒数由后端本地时钟计算，避免手机与 PS4 时钟不同步；非下载中记 0。
        long long elapsed = (t->state == TASK_DOWNLOADING && t->start_ts > 0)
                            ? (now - t->start_ts) : 0;
        // 剩余空间不足时停止追加新对象，保证括号闭合为合法 JSON。
        if (cap - o < 96) break;
        if (i != g_task_n - 1) JS_APPEND(",");
        JS_APPEND(
            "{\"id\":%d,\"url\":\"%s\",\"name\":\"%s\",\"state\":%d,\"size\":%zu,\"done\":%zu,"
            "\"sha256\":\"%s\",\"err\":\"%s\",\"install\":%s,\"install_msg\":\"%s\",\"path\":\"%s\",\"elapsed\":%lld,\"finish_sec\":%lld}",
            t->id, u, n, t->state, t->size, t->done_bytes, h, e,
            t->install ? "true" : "false", im, p, elapsed, t->finish_sec);
    }
    scePthreadMutexUnlock(&g_mtx);
    JS_APPEND("]}");
    out[o] = '\0';
}

void store_files_json(char *out, size_t cap)
{
    size_t o = 0;
    if (!out || cap == 0) return;
    JS_APPEND("{\"files\":[");
    scePthreadMutexLock(&g_mtx);
    for (int i = 0; i < g_file_n; ++i) {
        file_t *f = &g_files[i];
        char n[256], p[512], h[65];
        const char *hex = f->sha256[0] ? f->sha256 : lookup_task_hash(f->name, f->path);
        snprintf(h, sizeof(h), "%s", hex ? hex : "");
        esc_json(n, sizeof(n), f->name);
        esc_json(p, sizeof(p), f->path);
        esc_json(h, sizeof(h), h);
        if (cap - o < 96) break;
        if (i) JS_APPEND(",");
        JS_APPEND(
            "{\"name\":\"%s\",\"path\":\"%s\",\"size\":%zu,\"sha256\":\"%s\",\"mtime\":%lld}",
            n, p, f->size, h, f->mtime);
    }
    scePthreadMutexUnlock(&g_mtx);
    JS_APPEND("]}");
    out[o] = '\0';
}
