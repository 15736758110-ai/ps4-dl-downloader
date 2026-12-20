#ifndef DOWNLOAD_H
#define DOWNLOAD_H

#include <stddef.h>
#include <stdint.h>

// 清洗出安全文件名：剔除路径分隔符、冒号、通配符、引号与控制字符；
// 名称为空或本身就是链接时从 url 取末段；out 与 name/url 可重叠。
void sanitize_name(const char *name, const char *url, char *out, size_t cap);

// 下载工作线程：从任务表取 QUEUED 任务，下载到下载目录并校验哈希，回写状态/进度/哈希。
void download_start(void);

// 由 main 在 Net/Http/Ssl 初始化后注入 http 句柄。
void download_set_http(int http);

// 把本机已下载的 pkg 路径提交给 RPI 安装器（127.0.0.1:12800/add）入队安装。
// 返回 0 表示 RPI 接受（2xx），非 0 为状态码或错误码；out 记录结果串。
int installer_submit(const char *local_path, char *out, size_t cap);

// 下载限速：bps 字节/秒，0=不限速；供手机端接口读写。
void dl_set_rate_limit(long long bps);
long long dl_get_rate_limit(void);
// 诊断快照：当前限速 bps、累计节流等待次数与微秒。
void dl_get_rate_stats(long long *bps, uint64_t *wait_n, uint64_t *wait_us);

#endif // DOWNLOAD_H
