#ifndef PRIV_H
#define PRIV_H

#include <stddef.h>

// 路线C 探测：经 nexHEN IPC 对本进程解除沙箱，验证提权后能否删除/改名文件。
// 结果以 JSON 写入 out，供手机端 /api/priv 回读。
void priv_probe(char *out, size_t cap);

// 连本机回环口 9030 发一次 UNJAIL，返回是否收到 OK（已提权则无副作用）。
bool priv_unjail_once(void);

#endif // PRIV_H
