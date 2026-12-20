#include "priv.h"
#include "config.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <poll.h>
#include <stdint.h>
#include <ifaddrs.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

// nexHEN IPC 命令号（见 nexhen-src/common/headers/ipc.h）。
#define IPC_CMD_UNJAIL   0xDEADBEEFu
#define IPC_PORT_LOCAL  9030   // 127.0.0.1 回环口
#define IPC_PORT_NET    9028   // 全网卡口

// 失败阶段：0 socket 1 connect 2 poll 3 sosend 4 send 5 recv；6 表示成功。
struct probe_result {
    int rc;        // errno（成功为 0）
    int stage;     // 失败阶段
    uint32_t status; // daemon 返回的状态码（0 = IPC_OK）
};

static struct probe_result probe_one(const char *ip, uint16_t port)
{
    struct probe_result r = {0, 0, 0xFFFFFFFFu};

    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { r.rc = errno; r.stage = 0; return r; }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        close(s); r.rc = EINVAL; r.stage = 1; return r;
    }

    int fl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, fl | O_NONBLOCK);

    int rc = connect(s, (struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        r.rc = errno; r.stage = 1; close(s); return r;
    }

    struct pollfd pfd;
    pfd.fd = s; pfd.events = POLLOUT; pfd.revents = 0;
    int pr = poll(&pfd, 1, 5000);
    if (pr <= 0) {
        r.rc = ETIMEDOUT; r.stage = 2; close(s); return r;
    }

    int soerr = 0;
    socklen_t sl = sizeof(soerr);
    getsockopt(s, SOL_SOCKET, SO_ERROR, &soerr, &sl);
    if (soerr != 0) { r.rc = soerr; r.stage = 3; close(s); return r; }

    uint32_t cmd = htonl(IPC_CMD_UNJAIL);
    if (send(s, &cmd, sizeof(cmd), 0) < 0) {
        r.rc = errno; r.stage = 4; close(s); return r;
    }

    uint32_t status = 0;
    size_t got = 0;
    while (got < sizeof(status)) {
        struct pollfd rp;
        rp.fd = s; rp.events = POLLIN; rp.revents = 0;
        if (poll(&rp, 1, 5000) <= 0) {
            r.rc = ETIMEDOUT; r.stage = 5; close(s); return r;
        }
        int rr = recv(s, (char *)&status + got, (int)(sizeof(status) - got), 0);
        if (rr <= 0) {
            r.rc = errno ? errno : EIO; r.stage = 5; close(s); return r;
        }
        got += (size_t)rr;
    }

    r.status = ntohl(status);
    r.stage = 6;
    close(s);
    return r;
}

// 收集本机非回环 IPv4 地址，返回数量。
static int collect_local_addrs(char out[][INET_ADDRSTRLEN], int max)
{
    struct ifaddrs *ifs = NULL;
    int n = 0;
    if (getifaddrs(&ifs) != 0) return 0;

    for (struct ifaddrs *a = ifs; a && n < max; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET) continue;
        struct sockaddr_in *si = (struct sockaddr_in *)a->ifa_addr;
        if (ntohl(si->sin_addr.s_addr) >> 24 == 127) continue; // 跳过回环
        inet_ntop(AF_INET, &si->sin_addr, out[n], INET_ADDRSTRLEN);
        n++;
    }
    freeifaddrs(ifs);
    return n;
}

static bool path_exists(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0;
}

// 提权后在下载目录做删除/改名实测，记录系统调用返回、errno 与 stat 回读结果。
static void probe_fs(char *msg, size_t cap)
{
    char p1[512], p2[512];
    snprintf(p1, sizeof(p1), "%s/.priv_probe_%d.tmp", DL_DOWNLOAD_DIR, (int)getpid());
    snprintf(p2, sizeof(p2), "%s/.priv_probe_%d.renamed", DL_DOWNLOAD_DIR, (int)getpid());

    int fd = open(p1, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        snprintf(msg, cap, "create_errno=%d", errno);
        return;
    }
    write(fd, "probe", 5);
    close(fd);

    bool had1 = path_exists(p1);
    bool had2 = path_exists(p2);

    int rr = rename(p1, p2);
    int ren = errno;
    bool moved1 = !path_exists(p1);  // 源已不在
    bool moved2 = path_exists(p2);   // 新名已在

    int ru = unlink(p2);
    int del = errno;
    bool gone = !path_exists(p2);    // 删除后新名消失

    if (rr != 0) unlink(p1);

    snprintf(msg, cap,
        "rename_rc=%d ren=%d src_was=%d->%d dst_was=%d->%d; unlink_rc=%d del=%d gone=%d",
        rr, ren, had1, moved1, had2, moved2, ru, del, gone);
}

// 依次尝试本机非回环地址、回环地址，连指定端口发 UNJAIL。
static struct probe_result probe_unjail(uint16_t port)
{
    char addrs[8][INET_ADDRSTRLEN];
    int n = collect_local_addrs(addrs, 8);
    struct probe_result last = {EIO, 0, 0xFFFFFFFFu};

    for (int i = 0; i < n; ++i) {
        last = probe_one(addrs[i], port);
        if (last.rc == 0) return last;
    }

    last = probe_one("127.0.0.1", port);
    return last;
}

bool priv_unjail_once(void)
{
    struct probe_result r = probe_unjail(IPC_PORT_NET);
    if (r.rc == 0 && r.status == 0) return true;
    r = probe_unjail(IPC_PORT_LOCAL);
    return r.rc == 0 && r.status == 0;
}

void priv_probe(char *out, size_t cap)
{
    struct probe_result net_r = probe_unjail(IPC_PORT_NET);
    struct probe_result local_r = probe_unjail(IPC_PORT_LOCAL);

    bool unjailed = (net_r.rc == 0 && net_r.status == 0) ||
                    (local_r.rc == 0 && local_r.status == 0);

    char fs[256] = {0};
    if (unjailed) probe_fs(fs, sizeof(fs));

    snprintf(out, cap,
        "{\"pid\":%d,\"net\":{\"rc\":%d,\"stage\":%d,\"status\":%u},"
        "\"local\":{\"rc\":%d,\"stage\":%d,\"status\":%u},"
        "\"unjailed\":%s,\"fs\":\"%s\"}",
        (int)getpid(),
        net_r.rc, net_r.stage, net_r.status,
        local_r.rc, local_r.stage, local_r.status,
        unjailed ? "true" : "false", fs);
}
