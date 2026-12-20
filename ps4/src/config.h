#ifndef CONFIG_H
#define CONFIG_H

// 全局配置：监听端口、下载目录、二维码内容、版本号。
// 真机排障时先看日志 /data/dl_downloader.txt。

#define DL_APP_NAME      "PS4 下载器"
#define DL_APP_NAME_EN   "PS4 Downloader"
#define DL_VERSION       "2.12"
#define DL_BUILD_LABEL   "正式版"
#define DL_APP_AUTHOR    "龙先生"
#define DL_APP_AUTHOR_EN "Long Xiansheng"

// 同时下载的任务数：取 1，一次只下一个文件、其余排队串行；规避双任务共用同一批
// lane 上下文槽位的并发竞争。单任务内部仍按 DL_LANE_COUNT 分片并发拉取。
#define DL_WORKERS       1
// 单任务内部分片路数：3/5/6/8 路已真机跑通；10 路真机把 net pool 资源跑满（后续新任务
// sceNetPoolCreate 返回 0x80410117、hctx_init_fail）；9 路为介于 8/10 之间的实验性试探，
// 尚未上机实测。带分片级断点续传（.part.meta 记录各路偏移）；若建连失败/上下文初始化失败，
// 把此值改回 8 重新出包即可回退。
#define DL_LANE_COUNT    9
// 卡死看门狗：下载中任务连续多少秒无进度更新，判超时并自动回排队续传。
#define DL_STALL_SECONDS 300

#define LISTEN_PORT      13380

// 下载产物固定目录（Fios POSIX 路径）。
// 放在 nexHEN/pkgs：本机安装器（RPI）可读这个目录；下载完可直接入队安装。
#define DL_DOWNLOAD_DIR  "/data/nexHEN/pkgs"

// 二维码编码内容：手机扫码后打开的本机网页地址。
// 运行时优先用 getifaddrs 自动取本机 IP；此串仅在取不到本机地址时兜底，填示意占位。
#define DL_QR_TEXT       "http://192.168.1.100:13380/"

// 任务/文件表容量上限。
#define DL_MAX_TASKS     32
#define DL_MAX_FILES     128

// 帧缓冲分辨率（Pro 1080p）。
#define DL_FRAME_W       1920
#define DL_FRAME_H       1080
#define DL_FRAME_DEPTH   4

// 内置中文字体（子集化 ttf，随包打进 /app0）。
#define DL_FONT_PATH     "/app0/assets/fonts/NotoSC.ttf"

// 免责协议同意标记文件（写在下载目录，已验证可写）。
#define DL_AGREE_FILE    "/data/nexHEN/pkgs/.dl_agreed"

// 界面语言选择文件（0=中文，1=English），默认中文。
#define DL_LANG_FILE     "/data/nexHEN/pkgs/.dl_lang"

// 任务表持久化文件（崩溃/重启后读回重建任务与进度）。
#define DL_TASKS_FILE    "/data/nexHEN/pkgs/.dl_tasks.json"
#define DL_TASKS_TMP     "/data/nexHEN/pkgs/.dl_tasks.json.tmp"

#endif // CONFIG_H
