#ifndef STORE_H
#define STORE_H

#include <stddef.h>
#include <stdbool.h>
#include "config.h"

// 任务状态。
enum {
    TASK_QUEUED = 0,
    TASK_DOWNLOADING,
    TASK_DONE,
    TASK_ERROR,
    TASK_INSTALLED,
    TASK_PAUSED
};

typedef struct {
    int  id;
    char url[512];
    char name[256];
    char path[512];
    int  state;
    size_t size;
    size_t done_bytes;
    char sha256[65];
    char err[256];
    bool install;          // 是否下载完成后提交本机 RPI 安装
    char install_msg[256];// 安装提交结果记录
    long long mtime;
    long long last_tick;  // 最后一次进度更新的时间戳（秒），看门狗判超时用；不落盘
    long long start_ts;   // 本次下载开始时刻（秒），前端读秒计时用；不落盘
    long long finish_sec;  // 完成时固化的总用时（秒），完成态动效展示用；不落盘
} task_t;

typedef struct {
    char name[256];
    char path[512];
    size_t size;
    char sha256[65];
    long long mtime;
} file_t;

void store_init(void);

// 启动时从持久化文件读回任务表，并扫描磁盘 .part 残留校正进度。
// 未完成任务（含上次中断/暂停/失败/成品缺失的完成任务）启动后置暂停，
// 不自动入队下载，等用户手动“继续”才回排队；成品仍在的完成任务保持完成态。
void store_restore(void);

// 按 url 查进行中（排队/下载中/暂停）任务 id；无则返回 -1。
int  store_active_task_by_url(const char *url);

// 新增任务，返回任务 id（<0 表示表满）。同 url 已有进行中任务时返回已有 id，不重复入队。
int  store_add_task(const char *url, const char *name, bool install);
void store_set_task_state(int id, int state, const char *err);
void store_set_task_progress(int id, size_t done, size_t size);
void store_set_task_hash(int id, const char *hex);
void store_set_task_install(int id, const char *msg);
void store_set_task_path(int id, const char *path);

// 读取任务当前状态（下载线程轮询暂停标志用）；找不到返回 -1。
int  store_task_state(int id);

// 暂停 / 继续：下载中可暂停，暂停后可继续回排队；返回是否成功。
bool store_pause_task(int id);
bool store_resume_task(int id);

// 卡死看门狗：下载中任务超过 timeout 秒无进度更新，自动回排队并写错误信息；返回处理条数。
int  store_check_stalled(int timeout);

// 供下载线程取队首：加锁后把任务拷到本地副本并置为下载中，避免跨线程持有表内裸指针。
// 返回 true 表示取到任务；out 为本地快照。
bool store_find_queued_copy(task_t *out);

// 任务记录管理：删除单条（下载中不允许删）；清空已结束任务，返回条数。
bool store_delete_task(int id);
int  store_clear_finished(void);

// 把失败/排队任务重置回排队重新入队（保留 url/name/path，清错误信息）；下载中不可重置。
bool store_retry_task(int id);

// 文件表：扫描下载目录、删除、重命名。
void store_refresh_files(void);
bool store_delete_file(const char *path);
bool store_rename_file(const char *path, const char *newname);
int  store_last_errno(void);   // 上一次文件操作失败的 errno

// 任务表只读访问（加锁快照）：count 带回条数；store_task_at 把第 i 条拷到 out，越界返回 false。
int  store_task_count(void);
bool store_task_at(int i, task_t *out);

// 序列化为 JSON 字符串。
void store_tasks_json(char *out, size_t cap);
void store_files_json(char *out, size_t cap);

#endif // STORE_H
