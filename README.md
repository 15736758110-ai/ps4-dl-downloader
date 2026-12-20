# PS4 下载器（PS4 Downloader）

面向已破解 PS4（nexHEN 自制环境）的自制下载器：主机端原生界面 + 手机端网页，手机扫码/粘贴链接即可把文件推送到主机分片并发下载。当前版本 **V2.12 正式版**，作者：龙先生。

> 仅适用于配合 nexHEN 等自制环境使用；使用者自担责任，作者不承担使用后果及法律纠纷。

## 功能特点

- 分片并发：单任务内多路并发拉取，分片级断点续传（`.part.meta` 记录各路偏移）
- 断点续传：任务与进度持久化到 `.dl_tasks.json`，崩溃/重启后读回继续
- 手机推送：同一局域网内手机浏览器打开主机网页，扫码或粘贴链接下发下载
- 后台哈希：下载完成后异步回读整包计算 SHA-256 回填到记录
- 下载限速：后端令牌桶节流，手机端可选档位
- 双语界面：原生屏与手机端均支持中文 / English
- 稳定性看门狗：连续超时无进度的任务自动回排队续传

## 目录结构

```
ps4-dl-downloader/
├── ps4/
│   ├── Makefile              # 打包脚本（工具链、标题 ID、Content ID）
│   ├── src/                  # 主机端 C/C++ 源码
│   │   ├── config.h          # 全局配置：端口、目录、版本、路数、分辨率
│   │   ├── store.*           # 任务/文件表、落盘持久化、哈希回填
│   │   ├── download.*        # 分片并发、续传、上下文回收、看门狗
│   │   ├── server.cpp         # 局域网 HTTP 服务 + 内嵌手机端网页
│   │   ├── ui.* / graphics.* # 原生屏渲染、二维码、字号排版
│   │   ├── priv.* / log.*    # 沙箱探测、运行日志
│   │   └── qrcodegen.c       # 二维码编码
│   ├── assets/fonts/          # 内置中文字体子集（NotoSC.ttf）
│   ├── sce_sys/               # 图标、about 模块
│   ├── sce_module/            # 打包必需系统模块（libc.prx、libSceFios2.prx）
│   └── tools/                 # 图标生成、字体子集清单、网页注入脚本
├── tools/
│   ├── embed_html.py          # 把 web/index.html 注入 server.cpp
│   ├── gen_icon.py            # 生成主屏幕闪电图标 icon0.png
│   └── charset.txt            # 字体子集字符清单
└── web/
    └── index.html            # 手机端单文件网页（原生 JS，无构建依赖）
```

## 构建前置

- OpenOrbis PS4 工具链（`OO_PS4_TOOLCHAIN`）
- clang/llvm 12 工具链在 PATH
- SSL 运行库（`LD_LIBRARY_PATH` 指向 ssl11/lib）

编译与打包在 `ps4/` 目录下执行：

```bash
export PATH="<clang-llvm-12>/bin:$PATH"
export OO_PS4_TOOLCHAIN="<OpenOrbis>/PS4Toolchain"
export LD_LIBRARY_PATH="<ssl11>/lib:$LD_LIBRARY_PATH"
make clean
make
```

产物为 `ps4/<CONTENT_ID>.pkg`，安装需在已破解的自制环境中侧载。

## 运行时数据文件（主机侧，不在本仓库）

- 下载目录：`/data/nexHEN/pkgs/`
- 任务表：`.dl_tasks.json`
- 同意标记：`.dl_agreed`；语言选择：`.dl_lang`
- 运行日志：`/data/dl_downloader.txt`；启动打点：`/data/dl_boot.log`

主机局域网地址由 `getifaddrs` 自动获取，二维码与网页默认使用当前同源地址；源码中的地址为示意占位。

## 已知限制

- 哈希仅做整包回读校验，不与目标哈希比对。
- 多任务并发调度仍为单任务串行（`DL_WORKERS=1`），其余任务排队。
- 分片路数、看门狗时长等参数在 `ps4/src/config.h` 调整后需重新出包。
