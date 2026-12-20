#include "server.h"
#include "store.h"
#include "priv.h"
#include "download.h"
#include "config.h"
#include "ui.h"

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/stat.h>
#include <sys/time.h>

#include <orbis/Net.h>
#include <orbis/libkernel.h>

#define RECV_BUF       (64 * 1024)
#define WORKER_STACK   (1024UL * 1024UL)

// 内嵌最小可用 H5：与 PS4 同源，打开后粘贴链接推送，可看任务/文件。
static const char *WEB_PAGE = R"HTML(<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0, viewport-fit=cover">
<title>PS4 下载器 V2.12 正式版 · 手机端</title>
<style>
  :root{
    --bg:#0d1b2e; --card:#16293f; --card2:#1e3550; --line:#2c4563;
    --text:#e8f1fb; --muted:#93a9c2; --accent:#3a86ff; --warn:#e8893a; --danger:#d64545;
  }
  *{box-sizing:border-box;-webkit-tap-highlight-color:transparent;}
  html,body{margin:0;padding:0;}
  body{
    background:var(--bg); color:var(--text);
    font-family:-apple-system,BlinkMacSystemFont,"PingFang SC","Microsoft YaHei",Roboto,sans-serif;
    line-height:1.5; padding-bottom:48px;
  }
  header{
    position:sticky; top:0; z-index:10;
    background:rgba(15,20,25,.92); backdrop-filter:blur(6px);
    border-bottom:1px solid var(--line); padding:14px 16px;
  }
  header h1{margin:0;font-size:18px;}
  header .sub{font-size:12px;color:var(--muted);margin-top:2px;}
  .wrap{max-width:560px;margin:0 auto;padding:16px;display:flex;flex-direction:column;gap:14px;}
  .card{background:var(--card);border:1px solid var(--line);border-radius:14px;padding:14px;}
  .card h2{margin:0 0 4px;font-size:15px;display:flex;align-items:center;gap:8px;}
  .card h2 .dot{width:8px;height:8px;border-radius:50%;background:var(--muted);}
  .card .card-sub{font-size:11px;color:var(--muted);margin:0 0 10px 16px;}
  .card-head{display:flex;align-items:center;justify-content:space-between;gap:8px;}
  .card-head h2{margin:0;}
  label{display:block;font-size:12px;color:var(--muted);margin:8px 0 4px;}
  input[type=text],textarea{
    width:100%;background:var(--card2);border:1px solid var(--line);border-radius:10px;
    color:var(--text);padding:10px 12px;font-size:15px;outline:none;
  }
  textarea{min-height:72px;resize:vertical;font-family:inherit;}
  input:focus,textarea:focus{border-color:var(--accent);}
  .row{display:flex;gap:8px;flex-wrap:wrap;}
  .row .grow{flex:1;min-width:120px;}
  button{
    border:1px solid var(--line);background:var(--card2);color:var(--text);
    border-radius:10px;padding:10px 14px;font-size:15px;cursor:pointer;
  }
  button.primary{background:var(--accent);border-color:var(--accent);color:#fff;font-weight:600;}
  button.ghost{background:transparent;}
  button.small{font-size:13px;padding:6px 10px;}
  button.danger{color:var(--danger);}
  button.rate-btn.active{background:var(--accent);border-color:var(--accent);color:#fff;font-weight:600;}
  button:active{opacity:.85;}
  button:disabled{opacity:.45;cursor:not-allowed;}
  .btn-note{font-size:11px;color:var(--muted);margin-top:4px;}
  .btn-block{display:block;width:100%;}
  .status{font-size:13px;margin-top:8px;}
  .status.ok{color:var(--accent);}
  .status.err{color:var(--danger);}
  .status.muted{color:var(--muted);}
  .task-item,.file-item{
    background:var(--card2);border:1px solid var(--line);border-radius:10px;
    padding:10px 12px;margin-bottom:8px;
  }
  .task-name,.file-name{font-size:14px;word-break:break-all;}
  .task-meta,.file-meta{font-size:12px;color:var(--muted);margin-top:3px;word-break:break-all;}
  .task-title-row,.file-title-row{display:flex;justify-content:space-between;gap:8px;align-items:flex-start;}
  .bar{height:6px;background:#0d1116;border-radius:6px;margin-top:8px;overflow:hidden;}
  .bar>i{display:block;height:100%;background:var(--accent);border-radius:6px;width:0;}
  .ops{display:grid;grid-template-columns:repeat(3,1fr);gap:8px;margin-top:10px;}
  .op-btn{width:100%;font-size:15px;padding:11px 10px;border-radius:10px;}
  .empty{font-size:13px;color:var(--muted);padding:8px 0;}
  .hint{font-size:12px;color:var(--muted);margin-top:6px;}
  .badge{font-size:11px;padding:2px 8px;border-radius:8px;background:var(--card2);color:var(--muted);}
  .hash-row{font-size:11px;color:var(--muted);margin-top:3px;word-break:break-all;}
  .link-btn{border:none;background:none;color:var(--accent);padding:0;font-size:12px;cursor:pointer;}

  /* 完成态总用时：大字脉冲呼吸动效（缩放 + 金绿交替 + 微光） */
  .t-dur{margin-top:6px;font-size:18px;font-weight:700;display:none;}
  .t-dur.show{display:inline-block;animation:durPulse 1s ease-in-out infinite;}
  @keyframes durPulse{
    0%{transform:scale(1);color:#4ade80;text-shadow:0 0 6px rgba(74,222,128,.5);}
    50%{transform:scale(1.09);color:#ffd147;text-shadow:0 0 14px rgba(255,209,71,.75);}
    100%{transform:scale(1);color:#4ade80;text-shadow:0 0 6px rgba(74,222,128,.5);}
  }

  /* ===== 折叠：分区 ===== */
  .sec-toggle{
    border:none;background:none;color:var(--muted);padding:0 4px;cursor:pointer;
    font-size:13px;display:flex;align-items:center;gap:4px;
  }
  .sec-toggle .caret{display:inline-block;transition:transform .15s;}
  .card.collapsed .sec-toggle .caret{transform:rotate(-90deg);}
  .card.collapsed .list-body{display:none;}
  .card-head .h2{margin:0;display:flex;align-items:center;gap:8px;}
  /* ===== 折叠：条目详情 ===== */
  .title-row{cursor:pointer;user-select:none;}
  .title-row .badge{flex:0 0 auto;}
  .task-body,.file-body{display:none;}
  .task-item.open .task-body,.file-item.open .file-body{display:block;}
  .title-row .dot-state{width:7px;height:7px;border-radius:50%;flex:0 0 auto;align-self:center;}
  .title-row .name-wrap{flex:1;min-width:0;}
</style>
</head>
<body>
<header>
  <div style="display:flex;align-items:flex-start;justify-content:space-between;gap:10px;">
    <div>
      <h1 data-i18n="appTitle">PS4 下载器 · 手机端</h1>
      <div class="sub" data-i18n="appSub">V2.12 正式版 · 开发者：龙先生</div>
      <div class="sub" data-i18n="appDesc">手机只负责推送链接；下载、校验、安装都在 PS4 本机完成</div>
    </div>
    <button id="btnLang" class="small ghost" type="button">EN</button>
  </div>
</header>

<div class="wrap">

  <!-- ===== 连接设置 ===== -->
  <section class="card">
    <h2><span class="dot"></span><span data-i18n="connTitle">PS4 连接</span></h2>
    <p class="card-sub" data-i18n="connSub">连接同一局域网内的 PS4 主机</p>
    <label for="baseUrl" data-i18n="connAddrLabel">PS4 地址（含端口）</label>
    <input id="baseUrl" type="text" inputmode="url" placeholder="http://192.168.1.100:13380" autocomplete="off">
    <div class="row" style="margin-top:10px;">
      <button id="btnPing" class="grow" data-i18n="pingBtn">测试连接</button>
      <button id="btnProbe" class="ghost" data-i18n="probeBtn">权限探测</button>
    </div>
    <div class="btn-note" data-i18n="connNote">测试连接：查手机到 PS4 网络；权限探测：查 PS4 本机能否删/改文件</div>
    <div id="connStatus" class="status muted" data-i18n="connIdle">未连接</div>
  </section>

  <!-- ===== 下载限速 ===== -->
  <section class="card">
    <h2><span class="dot"></span><span data-i18n="rateTitle">下载限速</span></h2>
    <p class="card-sub" data-i18n="rateSub">限制 PS4 本机下载总带宽，不限速时跑满带宽</p>
    <div class="row" style="margin-top:10px;" id="rateRow">
      <button type="button" class="rate-btn grow" data-rate="0" data-i18n="rateNone">不限</button>
      <button type="button" class="rate-btn grow" data-rate="1048576">1 MB/s</button>
      <button type="button" class="rate-btn grow" data-rate="2097152">2 MB/s</button>
      <button type="button" class="rate-btn grow" data-rate="5242880">5 MB/s</button>
    </div>
    <div class="btn-note" data-i18n="rateNote">限速作用于 PS4 全部下载连接；切换即时生效，重启后恢复不限</div>
  </section>

  <!-- ===== 提交链接 ===== -->
  <section class="card">
    <h2><span class="dot"></span><span data-i18n="sendTitle">推送下载链接</span></h2>
    <p class="card-sub" data-i18n="sendSub">把链接发送到 PS4，由 PS4 本机下载到它自己的存储</p>
    <label for="urlInput" data-i18n="urlLabel">下载链接（http / https）</label>
    <textarea id="urlInput" placeholder="输入下载链接…" data-i18n-ph="phUrl"></textarea>
    <div class="btn-note" data-i18n="batchNote">支持一次粘贴多条链接，每行一条；重复链接自动跳过</div>
    <div class="row" style="margin-top:8px;">
      <button id="btnClear" class="ghost" data-i18n="clearBtn">清空</button>
    </div>
    <div class="row">
      <div class="grow"><div class="btn-note" data-i18n="clearNote">清空上方链接和文件名</div></div>
    </div>

    <label for="nameInput" data-i18n="nameLabel">保存文件名（可选，保存在 PS4 上）</label>
    <input id="nameInput" type="text" placeholder="留空则由 PS4 按链接自动命名" autocomplete="off" data-i18n-ph="phName">

    <label style="display:flex;align-items:center;gap:8px;margin-top:10px;">
      <input id="installPkg" type="checkbox" style="width:16px;height:16px;">
      <span data-i18n="installLabel">下载完成后提交本机安装（仅 .pkg 可用）</span>
    </label>

    <div class="row" style="margin-top:12px;">
      <button id="btnSend" class="primary grow" data-i18n="sendBtn">发送到 PS4</button>
    </div>
    <div class="btn-note" data-i18n="sendNote">把这条下载任务提交给 PS4 执行</div>
    <div id="sendStatus" class="status muted">—</div>
  </section>

  <!-- ===== 下载任务 ===== -->
  <section class="card" id="secTasks">
    <div class="card-head">
      <div class="h2">
        <button class="sec-toggle" data-sec="secTasks" title="收起/展开任务列表">
          <span class="caret">▾</span>
        </button>
        <span class="dot"></span><span data-i18n="tasksTitle">PS4 下载任务 <span class="badge" id="taskCount">0</span></span>
      </div>
      <button id="btnClearTasks" class="small ghost" data-i18n="clearTasksBtn">清空记录</button>
    </div>
    <div class="list-body">
      <p class="card-sub" data-i18n="tasksSub">推送到 PS4 的下载任务，最新的排在最前面；点条目可展开详情；进行中的任务不能删除</p>
      <div id="taskList"><div class="empty" data-i18n="taskEmpty">暂无任务</div></div>
    </div>
  </section>

  <!-- ===== 已下载文件 ===== -->
  <section class="card" id="secFiles">
    <div class="card-head">
      <div class="h2">
        <button class="sec-toggle" data-sec="secFiles" title="收起/展开文件列表">
          <span class="caret">▾</span>
        </button>
        <span class="dot"></span><span data-i18n="filesTitle">PS4 下载文件 <span class="badge" id="fileCount">0</span></span>
      </div>
    </div>
    <div class="list-body">
      <p class="card-sub" data-i18n="filesSub">保存在 PS4 下载目录里的文件，不是本机手机文件；点条目展开重命名/删除等操作</p>
      <div id="fileList"><div class="empty" data-i18n="fileEmpty">暂无文件</div></div>
    </div>
  </section>

  <!-- ===== 关于与免责 ===== -->
  <section class="card">
    <h2><span class="dot"></span><span data-i18n="aboutTitle">关于与免责</span></h2>
    <p class="card-sub" data-i18n="aboutSub">版本 V2.12 正式版 · 开发者：龙先生</p>
    <div class="hint" style="margin-top:8px;color:var(--text);" data-i18n="featTitle">软件特点</div>
    <div class="hint" data-i18n="feat5">· 九路分片并发，极限压榨带宽，跑满本机千兆专线</div>
    <div class="hint" data-i18n="feat1">· 手机网页推送链接，PS4 本机下载，不经电脑中转</div>
    <div class="hint" data-i18n="feat2">· 下载完成一键直装，自动入安装队列</div>
    <div class="hint" data-i18n="feat3">· 手机端远程改名、删除本机文件</div>
    <div class="hint" data-i18n="feat4">· 中文界面，任务与文件记录可查</div>
    <div class="hint" style="margin-top:8px;color:var(--text);" data-i18n="stepTitle">使用说明</div>
    <div class="hint" data-i18n="step1">1. 手机与 PS4 连接同一局域网</div>
    <div class="hint" data-i18n="step2">2. 手机相机扫 PS4 屏幕二维码，即可打开本页</div>
    <div class="hint" data-i18n="step3">3. 推送下载链接，由 PS4 本机下载</div>
    <div class="hint" data-i18n="step4">4. 下载完成可在文件端点「安装到 PS4」入队</div>
    <div class="hint" data-i18n="step5">5. 文件可在手机端远程改名、删除</div>
    <div class="hint" data-i18n="step6">6. 下载慢时，退出软件再进一次继续下载</div>
    <div class="hint" style="margin-top:8px;" data-i18n="permNote">文件改名、删除需 nexHEN 解除沙箱权限；可在上方「权限探测」查看是否生效。</div>
    <div class="hint" style="margin-top:6px;" data-i18n="nexhenNote">nexHEN 获取：github.com/ItsJokerZz/nexHEN/releases</div>
    <div class="hint" style="margin-top:10px;line-height:1.6;" data-i18n="disclaimer">免责声明：本软件仅推荐配合 nexHEN 自制环境使用；是否使用、如何使用由您自行决定并承担相应责任，作者不对任何使用后果及法律纠纷承担责任。</div>
  </section>

</div>

<script>
(function(){
  "use strict";

  var LS_BASE = "ps4dl_base";
  var LS_URL  = "ps4dl_last_url";
  var LS_LANG = "ps4dl_lang";

  // ---------- 中英文案 ----------
  var I18N = {
    zh: {
      appTitle:"PS4 下载器 · 手机端", appSub:"V2.12 正式版 · 开发者：龙先生",
      appDesc:"手机只负责推送链接；下载、校验、安装都在 PS4 本机完成",
      connTitle:"PS4 连接", connSub:"连接同一局域网内的 PS4 主机", connAddrLabel:"PS4 地址（含端口）",
      pingBtn:"测试连接", probeBtn:"权限探测",
      connNote:"测试连接：查手机到 PS4 网络；权限探测：查 PS4 本机能否删/改文件", connIdle:"未连接",
      rateTitle:"下载限速", rateSub:"限制 PS4 本机下载总带宽，不限速时跑满带宽",
      rateNone:"不限", rateNote:"限速作用于 PS4 全部下载连接；切换即时生效，重启后恢复不限",
      sendTitle:"推送下载链接", sendSub:"把链接发送到 PS4，由 PS4 本机下载到它自己的存储",
      urlLabel:"下载链接（http / https）", phUrl:"输入下载链接…", clearBtn:"清空", clearNote:"清空上方链接和文件名",
      nameLabel:"保存文件名（可选，保存在 PS4 上）", phName:"留空则由 PS4 按链接自动命名",
      installLabel:"下载完成后提交本机安装（仅 .pkg 可用）", sendBtn:"发送到 PS4", sendNote:"把这条下载任务提交给 PS4 执行",
      tasksTitle:"PS4 下载任务", clearTasksBtn:"清空记录",
      tasksSub:"推送到 PS4 的下载任务，最新的排在最前面；点条目可展开详情；进行中的任务不能删除", taskEmpty:"暂无任务",
      filesTitle:"PS4 下载文件", filesSub:"保存在 PS4 下载目录里的文件，不是本机手机文件；点条目展开重命名/删除等操作", fileEmpty:"暂无文件",
      aboutTitle:"关于与免责", aboutSub:"版本 V2.12 正式版 · 开发者：龙先生",
      featTitle:"软件特点", feat5:"· 九路分片并发，极限压榨带宽，跑满本机千兆专线", feat1:"· 手机网页推送链接，PS4 本机下载，不经电脑中转", feat2:"· 下载完成一键直装，自动入安装队列",
      feat3:"· 手机端远程改名、删除本机文件", feat4:"· 中文界面，任务与文件记录可查",
      stepTitle:"使用说明", step1:"1. 手机与 PS4 连接同一局域网", step2:"2. 手机相机扫 PS4 屏幕二维码，即可打开本页",
      step3:"3. 推送下载链接，由 PS4 本机下载", step4:"4. 下载完成可在文件端点「安装到 PS4」入队", step5:"5. 文件可在手机端远程改名、删除",
      step6:"6. 下载慢时，退出软件再进一次继续下载",
      permNote:"文件改名、删除需 nexHEN 解除沙箱权限；可在上方「权限探测」查看是否生效。",
      nexhenNote:"nexHEN 获取：github.com/ItsJokerZz/nexHEN/releases",
      disclaimer:"免责声明：本软件仅推荐配合 nexHEN 自制环境使用；是否使用、如何使用由您自行决定并承担相应责任，作者不对任何使用后果及法律纠纷承担责任。",
      st0:"排队中", st1:"下载中", st2:"下载完成", st3:"出错", st4:"已提交安装", st5:"已暂停",
      copyLink:"复制链接", copy:"复制", copyFull:"复制完整", delRecord:"删除记录", install:"安装到 PS4", rename:"重命名", del:"删除",
      retry:"重试下载", retryNote:"重新排队续传未完成部分（保留已下载进度）", retryFail:"重试失败：",
      pause:"暂停", resume:"继续", pauseNote:"暂停：保留已下载分片，可随时继续；继续：从断点续传",
      dupTip:"该链接已在队列中，已跳过", batchNote:"支持一次粘贴多条链接，每行一条；重复链接自动跳过",
      unnamed:"未命名", remain:" · 剩余 ", min:" 分钟", perSec:"/s",
      elapsed:" · 已用 ", sec:" 秒", min2:" 分 ", took:"用时 ",
      connGoing:"正在连接…", connOk:"已连接到 PS4", connFail:"连接失败：",
      probeGoing:"正在探测 PS4 本机权限…", probeFail:"探测失败：",
      pid:"进程 PID：", loop:"回环口 9030", net:"网络口 9028", unjail:"解除沙箱：", fs:"文件实测：",
      noResp:"：无响应", down:"：连不上（错误码 ", back:"）", connected:"：已连接，返回码 ", succ:"（成功）", fail:"（失败）",
      yes:"成功", no:"未成功",
      sendInvalid:"链接格式不正确，需以 http:// 或 https:// 开头", sendGoing:"正在发送…", sendOk:"已发送到 PS4", sendFail:"发送失败：",
      errNoAddr:"请先填写 PS4 地址", errOpFail:"操作失败", state:"状态 ",
      errPerm:"安装失败：安装器无权读取该文件（文件权限或目录受限）",
      errPkg:"安装失败：所选文件不是合法 PKG，仅 .pkg 可安装",
      errSource:"下载失败：无法连接下载源（海外站点可能不通，可换国内镜像/加速链）",
      err400:"请求被拒绝（400）：链接或文件不符合要求", total:" · 共 ",
      delRecordNote:"删除记录：仅清除这条任务条目，不删除已下载文件",
      installNote:"安装：加入 PS4 安装队列；重命名：改 PS4 文件名；删除：移除 PS4 该文件（操作不弹确认框）",
      delFail:"删除失败：", renameFail:"重命名失败：", clearFail:"清空失败：", renamePrompt:"新文件名（保存在 PS4）：",
      installing:"正在提交安装：", queued:"已加入 PS4 安装队列：", submitFail:"安装提交失败：", installFail:"安装失败："
    },
    en: {
      appTitle:"PS4 Downloader · Mobile", appSub:"V2.12 Release · Author: Long Xiansheng",
      appDesc:"Phone only pushes links; download, hash check and install run on the PS4.",
      connTitle:"PS4 Connection", connSub:"Connect to the PS4 on the same LAN", connAddrLabel:"PS4 address (with port)",
      pingBtn:"Test", probeBtn:"Permission probe",
      connNote:"Test: phone-to-PS4 network; probe: whether PS4 can rename/delete files", connIdle:"Not connected",
      rateTitle:"Download Speed Limit", rateSub:"Cap total PS4 download bandwidth; unlimited runs full speed",
      rateNone:"Unlimited", rateNote:"Applies to all PS4 downloads; takes effect immediately, resets after reboot",
      sendTitle:"Push a download link", sendSub:"Send the link to the PS4, which downloads it to its own storage",
      urlLabel:"Download link (http / https)", phUrl:"Enter download link…", clearBtn:"Clear", clearNote:"Clear link and file name",
      nameLabel:"File name (optional, saved on PS4)", phName:"Leave blank to auto-name from the link",
      installLabel:"Submit local install after download (.pkg only)", sendBtn:"Send to PS4", sendNote:"Submit this download task to the PS4",
      tasksTitle:"PS4 download tasks", clearTasksBtn:"Clear history",
      tasksSub:"Tasks pushed to the PS4, newest first; tap an item to expand; running tasks cannot be deleted", taskEmpty:"No tasks",
      filesTitle:"PS4 downloaded files", filesSub:"Files in the PS4 download folder, not on this phone; tap an item to rename/delete", fileEmpty:"No files",
      aboutTitle:"About & Disclaimer", aboutSub:"V2.12 Release · Author: Long Xiansheng",
      featTitle:"Features", feat5:"· 9-way split concurrency, maxes out the gigabit link", feat1:"· Push links from phone; PS4 downloads locally, no PC relay", feat2:"· One-click install; auto-queued after download",
      feat3:"· Rename/delete files remotely from phone", feat4:"· Localized UI; task & file history kept",
      stepTitle:"Steps", step1:"1. Connect phone and PS4 to the same LAN", step2:"2. Scan the QR code on the PS4 screen with your camera",
      step3:"3. Push a link; the PS4 downloads it locally", step4:"4. Tap 'Install to PS4' to queue after download", step5:"5. Rename/delete files from the phone",
      step6:"6. If slow, restart the app to resume",
      permNote:"Rename/delete need nexHEN sandbox unlock; use 'Permission probe' above to verify.",
      nexhenNote:"Get nexHEN: github.com/ItsJokerZz/nexHEN/releases",
      disclaimer:"Disclaimer: intended for use with the nexHEN homebrew environment. Use at your own discretion and responsibility; the author assumes no liability for any consequence or legal dispute.",
      st0:"Queued", st1:"Downloading", st2:"Done", st3:"Error", st4:"Install queued", st5:"Paused",
      copyLink:"Copy link", copy:"Copy", copyFull:"Copy full", delRecord:"Delete record", install:"Install to PS4", rename:"Rename", del:"Delete",
      retry:"Retry", retryNote:"Re-queue to resume the unfinished part (keeps progress)", retryFail:"Retry failed: ",
      pause:"Pause", resume:"Resume", pauseNote:"Pause: keep downloaded parts; Resume: continue from the breakpoint",
      dupTip:"This link is already in the queue, skipped", batchNote:"Paste multiple links at once, one per line; duplicates are skipped",
      unnamed:"Unnamed", remain:" · ETA ", min:" min", perSec:"/s",
      elapsed:" · elapsed ", sec:"s", min2:"m ", took:"took ",
      connGoing:"Connecting…", connOk:"Connected to PS4", connFail:"Connection failed: ",
      probeGoing:"Probing PS4 local permissions…", probeFail:"Probe failed: ",
      pid:"PID: ", loop:"Loop 9030", net:"Net 9028", unjail:"Sandbox unlock: ", fs:"File test: ",
      noResp:": no response", down:": unreachable (err ", back:")", connected:": connected, code ", succ:" (ok)", fail:" (fail)",
      yes:"yes", no:"no",
      sendInvalid:"Invalid link, must start with http:// or https://", sendGoing:"Sending…", sendOk:"Sent to PS4", sendFail:"Send failed: ",
      errNoAddr:"Enter the PS4 address first", errOpFail:"Operation failed", state:"State ",
      errPerm:"Install failed: installer cannot read the file (permission/folder restricted)",
      errPkg:"Install failed: not a valid PKG; only .pkg can be installed",
      errSource:"Download failed: cannot reach source (overseas site may be blocked; try a mirror)",
      err400:"Rejected (400): link or file not acceptable", total:" · total ",
      delRecordNote:"Delete record: removes this task entry only, not the downloaded file",
      installNote:"Install: queue on PS4; Rename: change PS4 file name; Delete: remove the PS4 file (no confirm prompt)",
      delFail:"Delete failed: ", renameFail:"Rename failed: ", clearFail:"Clear failed: ", renamePrompt:"New file name (saved on PS4): ",
      installing:"Submitting install: ", queued:"Added to PS4 install queue: ", submitFail:"Install submit failed: ", installFail:"Install failed: "
    }
  };

  var curLang = (function(){
    try{ return localStorage.getItem(LS_LANG) === "en" ? "en" : "zh"; }catch(e){ return "zh"; }
  })();
  function t(key){ return (I18N[curLang] && I18N[curLang][key]) || I18N.zh[key] || key; }
  function saveLang(){ try{ localStorage.setItem(LS_LANG, curLang); }catch(e){} }
  function applyLang(){
    document.querySelectorAll("[data-i18n]").forEach(function(el){ el.textContent = t(el.getAttribute("data-i18n")); });
    document.querySelectorAll("[data-i18n-ph]").forEach(function(el){ el.placeholder = t(el.getAttribute("data-i18n-ph")); });
    var btn = document.getElementById("btnLang");
    if(btn) btn.textContent = curLang === "zh" ? "EN" : "中";
    document.documentElement.lang = curLang === "zh" ? "zh-CN" : "en";
    document.title = t("appTitle");
  }
  function toggleLang(){ curLang = curLang === "zh" ? "en" : "zh"; saveLang(); applyLang(); refresh(); }

  var baseUrlEl = document.getElementById("baseUrl");
  var urlEl     = document.getElementById("urlInput");
  var nameEl    = document.getElementById("nameInput");
  var connEl    = document.getElementById("connStatus");
  var sendEl    = document.getElementById("sendStatus");
  var taskList  = document.getElementById("taskList");
  var fileList  = document.getElementById("fileList");
  var taskCount = document.getElementById("taskCount");
  var fileCount = document.getElementById("fileCount");
  var rateRow   = document.getElementById("rateRow");

  var pollTimer = null;
  var lastTick = {};   // id -> {done, t} 用于估算速率
  var openSet = {};    // key -> true，已展开条目；轮询局部更新时保留展开态

  // ---------- 工具 ----------
  function normalizeBase(u){
    if(!u) return "";
    u = u.trim();
    while(u.endsWith("/")) u = u.slice(0, -1);
    return u;
  }
  function saveBase(){ try{ localStorage.setItem(LS_BASE, baseUrlEl.value.trim()); }catch(e){} }
  function loadBase(){
    var v = "";
    try{ v = localStorage.getItem(LS_BASE) || ""; }catch(e){}
    // 页面由 PS4 同源下发时，默认直接用当前地址，避免 DHCP 换 IP 后失效。
    baseUrlEl.value = v || (location.origin && location.origin.indexOf("http") === 0 ? location.origin : "http://192.168.1.100:13380");
  }
  function setStatus(el, text, kind){
    el.textContent = text;
    el.className = "status " + (kind || "muted");
  }
  function fmtSize(n){
    if(typeof n !== "number" || isNaN(n)) return "—";
    if(n < 1024) return n + " B";
    var u = ["KB","MB","GB"], i = -1;
    do{ n /= 1024; i++; }while(n >= 1024 && i < u.length-1);
    return n.toFixed(1) + " " + u[i];
  }
  function fmtTime(ts){
    if(!ts || typeof ts !== "number") return "";
    var d = new Date(ts * 1000);
    function p(x){ return (x < 10 ? "0" : "") + x; }
    return d.getFullYear() + "-" + p(d.getMonth()+1) + "-" + p(d.getDate()) + " " + p(d.getHours()) + ":" + p(d.getMinutes());
  }
  function esc(s){
    return String(s == null ? "" : s).replace(/[&<>"']/g, function(c){
      return {"&":"&amp;","<":"&lt;",">":"&gt;",'"':"&quot;","'":"&#39;"}[c];
    });
  }
  function truncate(s, n){
    s = String(s || "");
    return s.length > n ? s.slice(0, n) + "…" : s;
  }
  function fallbackCopy(txt){
    try{
      var ta = document.createElement("textarea");
      ta.value = txt; ta.style.position = "fixed"; ta.style.opacity = "0";
      document.body.appendChild(ta); ta.select();
      var ok = document.execCommand("copy");
      document.body.removeChild(ta); return ok;
    }catch(e){ return false; }
  }
  function copyText(txt){
    if(!txt) return;
    if(navigator.clipboard && navigator.clipboard.writeText){
      navigator.clipboard.writeText(txt).catch(function(){ fallbackCopy(txt); });
    }else{
      fallbackCopy(txt);
    }
  }
  function api(method, path, body){
    var base = normalizeBase(baseUrlEl.value);
    if(!base) return Promise.reject(new Error(t("errNoAddr")));
    var opt = { method: method, headers: { "Content-Type": "application/json" }, cache: "no-store" };
    if(body !== undefined) opt.body = JSON.stringify(body);
    return fetch(base + path, opt).then(function(r){
      if(!r.ok) throw new Error("HTTP " + r.status);
      return r.json().catch(function(){ return {}; });
    }).then(function(data){
      if(data && data.status === "error"){
        var extra = data.errno ? ("（errno=" + data.errno + "）") : "";
        throw new Error((data.msg || t("errOpFail")) + extra);
      }
      return data;
    });
  }
  function validUrl(u){
    return /^https?:\/\/.+/i.test(u.trim());
  }

  // 错误信息转中文 + 折叠长原文
  function friendlyErr(raw){
    if(!raw || !raw.trim()) return "";
    var s = String(raw);
    if(s.indexOf("Permission denied") >= 0 || s.indexOf("打开安装包") >= 0)
      return t("errPerm");
    if(s.indexOf("Expected an absolute .pkg path") >= 0)
      return t("errPkg");
    if(s.indexOf("0x8095170D") >= 0 || s.indexOf("0x80431068") >= 0)
      return t("errSource");
    if(s.indexOf("status=400") >= 0)
      return t("err400");
    return truncate(s, 60);
  }

  // ---------- 连接测试 ----------
  function ping(){
    setStatus(connEl, t("connGoing"), "muted");
    api("GET", "/").then(function(){
      setStatus(connEl, t("connOk"), "ok");
    }).catch(function(e){
      setStatus(connEl, t("connFail") + e.message, "err");
    });
  }

  // 权限探测：经 PS4 本机 IPC 尝试解除沙箱，回读删/改文件实测结果。
  function probe(){
    setStatus(connEl, t("probeGoing"), "muted");
    function port(tag, p){
      if(!p) return tag + t("noResp");
      if(p.rc !== 0) return tag + t("down") + p.rc + t("back");
      return tag + t("connected") + p.status + (p.status === 0 ? t("succ") : t("fail"));
    }
    api("GET", "/api/priv").then(function(d){
      var lines = [
        t("pid") + (d.pid == null ? "—" : d.pid),
        port(t("loop"), d.local),
        port(t("net"), d.net),
        t("unjail") + (d.unjailed ? t("yes") : t("no")),
        t("fs") + (d.fs || "—")
      ];
      connEl.style.whiteSpace = "pre-line";
      setStatus(connEl, lines.join("\n"), d.unjailed ? "ok" : "muted");
    }).catch(function(e){
      setStatus(connEl, t("probeFail") + e.message, "err");
    });
  }

  // ---------- 下载限速 ----------
  function refreshRateActive(rate){
    var btns = rateRow.querySelectorAll(".rate-btn");
    for (var i = 0; i < btns.length; ++i) {
      btns[i].classList.toggle("active", parseInt(btns[i].dataset.rate, 10) === rate);
    }
  }
  function loadRate(){
    api("GET", "/api/rate").then(function(d){
      refreshRateActive(d && typeof d.rate === "number" ? d.rate : 0);
    }).catch(function(){ refreshRateActive(0); });
  }
  function setRate(rate){
    api("POST", "/api/rate", { rate: rate }).then(function(){
      refreshRateActive(rate);
    }).catch(function(){ /* 失败保持现状高亮 */ });
  }
  if (rateRow) {
    rateRow.addEventListener("click", function(ev){
      var b = ev.target.closest(".rate-btn");
      if(!b) return;
      setRate(parseInt(b.dataset.rate, 10));
    });
  }

  // ---------- 清空 ----------
  function clearAll(){
    urlEl.value = ""; nameEl.value = "";
    setStatus(sendEl, "—", "muted");
  }

  // 把文本按换行/逗号/分号拆成多条链接，去空白、去空项。
  function splitLinks(text){
    return String(text || "").split(/[\n\r,;]+/)
      .map(function(s){ return s.trim(); })
      .filter(function(s){ return s; });
  }

  // ---------- 发送 ----------
  function send(){
    var links = splitLinks(urlEl.value);
    if(!links.length){ setStatus(sendEl, t("sendInvalid"), "err"); return; }
    var bad = links.filter(function(u){ return !validUrl(u); });
    if(bad.length){ setStatus(sendEl, t("sendInvalid"), "err"); return; }
    var name = nameEl.value.trim();
    var install = document.getElementById("installPkg").checked;
    var multi = links.length > 1;
    setStatus(sendEl, t("sendGoing"), "muted");
    var tasks = links.map(function(u){
      return api("POST", "/add", { url: u, name: multi ? "" : name, install: install })
        .then(function(res){ return { ok: true, dup: !!(res && res.duplicated) }; })
        .catch(function(e){ return { ok: false, err: e.message }; });
    });
    Promise.all(tasks).then(function(results){
      var ok = 0, dup = 0, fail = 0;
      results.forEach(function(r){ if(!r.ok) fail++; else if(r.dup) dup++; else ok++; });
      if(fail === 0){
        var msg = t("sendOk") + (ok ? ("  +" + ok) : "") + (dup ? (" · " + t("dupTip") + " ×" + dup) : "");
        setStatus(sendEl, msg, "ok");
        try{ localStorage.setItem(LS_URL, links[0]); }catch(e){}
      }else{
        setStatus(sendEl, t("sendFail") + fail, "err");
      }
      refresh();
    });
  }

  // ---------- 任务 / 文件渲染 ----------
  function speedLine(tk){
    if(tk.state !== 1 || typeof tk.done !== "number" || typeof tk.size !== "number" || tk.size <= 0) return "";
    var now = Date.now();
    var prev = lastTick[tk.id];
    var rate = 0;
    if(prev){
      var dt = (now - prev.t) / 1000;
      if(dt > 0.5){
        rate = (tk.done - prev.done) / dt;
        lastTick[tk.id] = { done: tk.done, t: now };
      }
    }else{
      lastTick[tk.id] = { done: tk.done, t: now };
    }
    return rate > 0 ? " · " + fmtSize(rate) + t("perSec") : "";
  }

  // 下载计时器：已用秒数由后端本地时钟计算下发，前端直接显示；暂停/排队/完成不显示。
  function fmtDur(sec){
    sec = Math.max(0, Math.floor(sec || 0));
    if(sec < 60) return sec + t("sec");
    return Math.floor(sec/60) + t("min2") + (sec % 60) + t("sec");
  }
  function timerLine(tk){
    if(tk.state !== 1 || typeof tk.elapsed !== "number" || tk.elapsed <= 0) return "";
    return t("elapsed") + fmtDur(tk.elapsed);
  }

  function taskPct(tk){
    return (typeof tk.done === "number" && typeof tk.size === "number" && tk.size > 0)
      ? Math.max(0, Math.min(100, Math.round(tk.done / tk.size * 100))) : null;
  }

  // 任务条目骨架：按钮/静态结构只建一次，进度等动态区每轮局部更新，避免整段 innerHTML 重建打断点击。
  function buildTaskItem(){
    var el = document.createElement("div");
    el.className = "task-item";
    el.innerHTML =
      '<div class="title-row task-title-row" data-toggle-item>' +
        '<span class="dot-state"></span>' +
        '<div class="name-wrap"><div class="task-name"></div></div>' +
        '<span class="badge"></span>' +
      '</div>' +
      '<div class="task-body">' +
        '<div class="task-meta t-meta"></div>' +
        '<div class="t-dur"></div>' +
        '<div class="task-meta t-err" hidden></div>' +
        '<div class="task-meta t-url"></div>' +
        '<div class="hash-row t-hash" hidden></div>' +
        '<div class="bar t-bar"><i></i></div>' +
        '<div class="ops t-ops"></div>' +
        '<div class="btn-note t-note"></div>' +
      '</div>';
    return el;
  }

  function taskOpsHtml(tk){
    var delBtn = (tk.state !== 1)
      ? '<button class="small ghost danger" data-tact="delete" data-id="' + tk.id + '">' + t("delRecord") + '</button>' : '';
    var retryBtn = (tk.state === 3)
      ? '<button class="small ghost" data-tact="retry" data-id="' + tk.id + '">' + t("retry") + '</button>' : '';
    var pauseBtn = (tk.state === 1)
      ? '<button class="small ghost" data-tact="pause" data-id="' + tk.id + '">' + t("pause") + '</button>'
      : (tk.state === 5)
        ? '<button class="small ghost" data-tact="resume" data-id="' + tk.id + '">' + t("resume") + '</button>' : '';
    return '<div class="ops">' + retryBtn + pauseBtn + delBtn +
      '<button class="link-btn" data-copy="' + esc(tk.url || "") + '">' + t("copyLink") + '</button></div>';
  }

  function updateTaskItem(node, tk){
    var STATE = [t("st0"),t("st1"),t("st2"),t("st3"),t("st4"),t("st5")];
    var DOT   = {0:"var(--muted)",1:"var(--accent)",2:"#3a86ff",3:"var(--danger)",4:"var(--warn)",5:"#9aa5b1"};
    var pct = taskPct(tk);
    var stateText = STATE[tk.state] || (t("state") + tk.state);
    var errTxt = friendlyErr(tk.err || tk.install_msg);
    var size = (typeof tk.size === "number" && tk.size > 0) ? t("total") + fmtSize(tk.size) : "";
    var pctText = (pct !== null) ? pct + "%" : "";

    node.querySelector(".task-name").textContent = tk.name || tk.url || t("unnamed");
    node.querySelector(".dot-state").style.background = DOT[tk.state] || "var(--muted)";
    node.querySelector(".badge").textContent = stateText;
    node.querySelector(".t-meta").textContent = stateText + (pctText ? " · " + pctText : "") + size + speedLine(tk) + timerLine(tk);

    var durEl = node.querySelector(".t-dur");
    if((tk.state === 2 || tk.state === 4) && typeof tk.finish_sec === "number" && tk.finish_sec > 0){
      durEl.textContent = t("took") + fmtDur(tk.finish_sec);
      durEl.classList.add("show");
    } else {
      durEl.textContent = "";
      durEl.classList.remove("show");
    }

    var errEl = node.querySelector(".t-err");
    if(errTxt){ errEl.hidden = false; errEl.style.color = "var(--danger)"; errEl.textContent = errTxt; }
    else { errEl.hidden = true; errEl.textContent = ""; }

    node.querySelector(".t-url").textContent = truncate(tk.url || "", 80);

    var hashEl = node.querySelector(".t-hash");
    if(tk.sha256){
      hashEl.hidden = false;
      hashEl.innerHTML = "SHA-256：" + esc(tk.sha256) +
        ' <button class="link-btn" data-copy="' + esc(tk.sha256) + '">' + t("copy") + '</button>';
    } else { hashEl.hidden = true; hashEl.innerHTML = ""; }

    var barI = node.querySelector(".t-bar i");
    if(pct === null){ barI.parentElement.hidden = true; }
    else { barI.parentElement.hidden = false; barI.style.width = pct + "%"; }

    // 按钮区仅在状态变化时重建，避免每秒替换按钮节点导致触摸点击落空。
    if(node.dataset.state !== String(tk.state)){
      node.dataset.state = String(tk.state);
      node.querySelector(".t-ops").innerHTML = taskOpsHtml(tk);
    }

    var note = tk.state === 3 ? t("retryNote") : (tk.state === 1 || tk.state === 5) ? t("pauseNote") : t("delRecordNote");
    node.querySelector(".t-note").textContent = note;

    node.classList.toggle("open", !!openSet[node.dataset.key]);
  }

  function renderTasks(list){
    if(!list || !list.length){
      taskList.innerHTML = '<div class="empty">' + t("taskEmpty") + '</div>';
      taskCount.textContent = "0";
      return;
    }
    list = list.slice().sort(function(a,b){ return b.id - a.id; });
    taskCount.textContent = String(list.length);
    taskList.querySelectorAll(".empty").forEach(function(n){ n.remove(); });

    var existing = {};
    Array.prototype.forEach.call(taskList.children, function(n){ if(n.dataset.key) existing[n.dataset.key] = n; });
    var seen = {};
    list.forEach(function(tk){
      var key = "t" + tk.id;
      seen[key] = true;
      var node = existing[key];
      if(!node){
        node = buildTaskItem(); node.dataset.key = key;
        if(tk.state === 1 || tk.state === 5) openSet[key] = true;  // 下载中/暂停默认展开
        taskList.appendChild(node);
      }
      updateTaskItem(node, tk);
    });
    Object.keys(existing).forEach(function(k){ if(!seen[k]) { existing[k].remove(); delete openSet[k]; } });
  }

  function buildFileItem(){
    var el = document.createElement("div");
    el.className = "file-item";
    el.innerHTML =
      '<div class="title-row file-title-row" data-toggle-item>' +
        '<div class="name-wrap"><div class="file-name"></div></div>' +
        '<span class="badge"></span>' +
      '</div>' +
      '<div class="file-body">' +
        '<div class="file-meta f-meta"></div>' +
        '<div class="hash-row f-hash" hidden></div>' +
        '<div class="ops f-ops"></div>' +
        '<div class="btn-note f-note"></div>' +
      '</div>';
    return el;
  }

  function updateFileItem(node, f){
    var size = typeof f.size === "number" ? fmtSize(f.size) : "—";
    var time = f.mtime ? fmtTime(f.mtime) : "";
    node.dataset.path = f.path || "";
    node.querySelector(".file-name").textContent = f.name || f.path || t("unnamed");
    node.querySelector(".badge").textContent = size;
    node.querySelector(".f-meta").textContent = size + (time ? " · " + time : "");

    var hashEl = node.querySelector(".f-hash");
    if(f.sha256){
      hashEl.hidden = false;
      hashEl.innerHTML = "SHA-256：" + esc(String(f.sha256).slice(0,16)) + "…" +
        ' <button class="link-btn" data-copy="' + esc(f.sha256) + '">' + t("copyFull") + '</button>';
    } else { hashEl.hidden = true; hashEl.innerHTML = ""; }

    node.classList.toggle("open", !!openSet[node.dataset.key]);
  }

  function renderFiles(list){
    if(!list || !list.length){
      fileList.innerHTML = '<div class="empty">' + t("fileEmpty") + '</div>';
      fileCount.textContent = "0";
      return;
    }
    list = list.slice().sort(function(a,b){ return (b.mtime||0) - (a.mtime||0); });
    fileCount.textContent = String(list.length);
    fileList.querySelectorAll(".empty").forEach(function(n){ n.remove(); });

    var existing = {};
    Array.prototype.forEach.call(fileList.children, function(n){ if(n.dataset.key) existing[n.dataset.key] = n; });
    var seen = {};
    list.forEach(function(f){
      var key = "f" + (f.path || f.name || "");
      seen[key] = true;
      var node = existing[key];
      if(!node){
        node = buildFileItem(); node.dataset.key = key;
        node.querySelector(".f-ops").innerHTML =
          '<button class="op-btn primary" data-act="install">' + t("install") + '</button>' +
          '<button class="op-btn ghost" data-act="rename">' + t("rename") + '</button>' +
          '<button class="op-btn ghost danger" data-act="delete">' + t("del") + '</button>';
        node.querySelector(".f-note").textContent = t("installNote");
        fileList.appendChild(node);
      }
      updateFileItem(node, f);
    });
    Object.keys(existing).forEach(function(k){ if(!seen[k]) { existing[k].remove(); delete openSet[k]; } });
  }

  function loadTasks(){
    api("GET", "/api/tasks").then(function(res){
      try { renderTasks(res && res.tasks); }
      catch(e){ /* 单条渲染异常不清空已有列表 */ }
    }).catch(function(){ /* 瞬时失败不清空已有列表 */ });
  }
  function loadFiles(){
    api("GET", "/api/files").then(function(res){
      try { renderFiles(res && res.files); }
      catch(e){ /* 单条渲染异常不清空已有列表 */ }
    }).catch(function(){ /* 瞬时失败不清空已有列表 */ });
  }
  function refresh(){ loadTasks(); loadFiles(); }

  // ---------- 任务 / 文件操作（事件委托） ----------
  taskList.addEventListener("click", function(ev){
    var btn = ev.target.closest("button");
    if(!btn) return;
    if(btn.getAttribute("data-copy")){ copyText(btn.getAttribute("data-copy")); return; }
    if(btn.getAttribute("data-tact") === "retry"){
      api("POST", "/api/tasks/retry", { id: Number(btn.getAttribute("data-id")) })
        .then(refresh).catch(function(e){ setStatus(connEl, t("retryFail") + e.message, "err"); });
      return;
    }
    if(btn.getAttribute("data-tact") === "pause"){
      api("POST", "/api/tasks/pause", { id: Number(btn.getAttribute("data-id")) })
        .then(refresh).catch(function(e){ setStatus(connEl, t("retryFail") + e.message, "err"); });
      return;
    }
    if(btn.getAttribute("data-tact") === "resume"){
      api("POST", "/api/tasks/resume", { id: Number(btn.getAttribute("data-id")) })
        .then(refresh).catch(function(e){ setStatus(connEl, t("retryFail") + e.message, "err"); });
      return;
    }
    if(btn.getAttribute("data-tact") === "delete"){
      // 删除记录不弹确认框，点击直接删除这条任务条目；已下载文件保留。
      api("POST", "/api/tasks/delete", { id: Number(btn.getAttribute("data-id")) })
        .then(refresh).catch(function(e){ setStatus(connEl, t("delFail") + e.message, "err"); });
    }
  });

  fileList.addEventListener("click", function(ev){
    var btn = ev.target.closest("button");
    if(!btn) return;
    var item = btn.closest(".file-item");
    var path = item ? item.getAttribute("data-path") : "";
    var act  = btn.getAttribute("data-act");
    if(btn.getAttribute("data-copy")){ copyText(btn.getAttribute("data-copy")); return; }
    if(act === "install"){
      var iname = item.querySelector(".file-name").textContent;
      setStatus(connEl, t("installing") + iname, "muted");
      api("POST", "/api/install", { path: path }).then(function(res){
        if(res && res.status === "ok"){
          setStatus(connEl, t("queued") + iname, "ok");
        }else{
          setStatus(connEl, t("submitFail") + (res && res.result ? res.result : ""), "err");
        }
        refresh();
      }).catch(function(e){ setStatus(connEl, t("installFail") + e.message, "err"); });
    }else if(act === "delete"){
      api("POST", "/api/delete", { path: path }).then(refresh)
        .catch(function(e){ setStatus(connEl, t("delFail") + e.message, "err"); });
    }else if(act === "rename"){
      var old = item.querySelector(".file-name").textContent;
      var nw = prompt(t("renamePrompt"), old);
      if(nw === null || !nw.trim()) return;
      api("POST", "/api/rename", { path: path, name: nw.trim() }).then(refresh)
        .catch(function(e){ setStatus(connEl, t("renameFail") + e.message, "err"); });
    }
  });

  document.getElementById("btnClearTasks").addEventListener("click", function(){
    // 清空记录不弹确认框，点击直接清空已结束任务；进行中的任务保留。
    api("POST", "/api/tasks/clear", {}).then(refresh)
      .catch(function(e){ setStatus(connEl, t("clearFail") + e.message, "err"); });
  });

  // ---------- 分区折叠（状态记本地） ----------
  var LS_COLLAPSE = "ps4dl_collapsed";
  function getCollapse(){ try{ return JSON.parse(localStorage.getItem(LS_COLLAPSE) || "{}"); }catch(e){ return {}; } }
  function setCollapse(map){ try{ localStorage.setItem(LS_COLLAPSE, JSON.stringify(map)); }catch(e){} }
  function applyCollapse(){
    var map = getCollapse();
    document.querySelectorAll(".sec-toggle").forEach(function(btn){
      var sec = document.getElementById(btn.getAttribute("data-sec"));
      if(sec) sec.classList.toggle("collapsed", !!map[btn.getAttribute("data-sec")]);
    });
  }
  document.querySelectorAll(".sec-toggle").forEach(function(btn){
    btn.addEventListener("click", function(){
      var id = btn.getAttribute("data-sec");
      var sec = document.getElementById(id);
      var map = getCollapse();
      map[id] = !map[id];
      setCollapse(map);
      if(sec) sec.classList.toggle("collapsed", map[id]);
    });
  });

  // ---------- 条目详情展开/收起（事件委托） ----------
  function bindToggleItem(container){
    container.addEventListener("click", function(ev){
      if(ev.target.closest("button")) return;      // 按钮操作不触发展开
      var row = ev.target.closest("[data-toggle-item]");
      if(!row) return;
      var item = row.closest(".task-item,.file-item");
      if(item){
        item.classList.toggle("open");
        if(item.dataset.key){
          if(item.classList.contains("open")) openSet[item.dataset.key] = true;
          else delete openSet[item.dataset.key];
        }
      }
    });
  }
  bindToggleItem(taskList);
  bindToggleItem(fileList);
  applyCollapse();

  // ---------- 绑定 & 启动 ----------
  document.getElementById("btnPing").addEventListener("click", ping);
  document.getElementById("btnProbe").addEventListener("click", probe);
  document.getElementById("btnClear").addEventListener("click", clearAll);
  document.getElementById("btnSend").addEventListener("click", send);
  document.getElementById("btnLang").addEventListener("click", toggleLang);
  baseUrlEl.addEventListener("change", saveBase);

  applyLang();
  loadBase();
  var last = "";
  try{ last = localStorage.getItem(LS_URL) || ""; }catch(e){}
  if(last) urlEl.value = last;

  ping();
  refresh();
  loadRate();

  // 链式 setTimeout 轮询：单轮异常被兜住，不会中断后续轮询；回前台立即刷新一次。
  // 页面隐藏（切后台/锁屏）时跳过本轮请求，避免手机费电、PS4 端无谓响应；回前台由下方事件立即刷新。
  function pollStep(){
    if (!document.hidden) {
      try { refresh(); } catch(e) { /* 忽略单轮渲染/请求异常，继续下一轮 */ }
    }
    pollTimer = setTimeout(pollStep, 1000);
  }
  pollTimer = setTimeout(pollStep, 1000);
  document.addEventListener("visibilitychange", function(){
    if (!document.hidden) { try { refresh(); } catch(e) {} }
  });
  window.__dlRefresh = refresh;
})();
</script>
</body>
</html>
)HTML";

// 日志每次以追加方式打开写入再关闭：不持有常驻句柄，避免与下载线程的追加句柄
// 因文件位置指针互相覆盖（v32 实测下载段日志被 server 常驻句柄冲掉）。
static void logf(const char *fmt, ...)
{
    FILE *f = fopen("/data/dl_downloader.txt", "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fflush(f);
    fclose(f);
}

static const char *find_sep(const char *buf, size_t n)
{
    if (n < 4) return NULL;
    for (size_t i = 0; i + 4 <= n; ++i)
        if (buf[i]=='\r'&&buf[i+1]=='\n'&&buf[i+2]=='\r'&&buf[i+3]=='\n')
            return buf + i;
    return NULL;
}

static size_t parse_content_length(const char *head, size_t head_len)
{
    static const char key[] = "content-length:";
    const char *p = head;
    while (p < head + head_len) {
        const char *eol = strstr(p, "\r\n");
        if (!eol) break;
        size_t ln = (size_t)(eol - p);
        if (ln >= 15) {
            int match = 1;
            for (int i = 0; i < 15; ++i) {
                char c = p[i];
                if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
                if (c != key[i]) { match = 0; break; }
            }
            if (match) {
                const char *v = p + 15;
                while (*v == ' ' || *v == '\t') v++;
                return (size_t)strtoul(v, NULL, 10);
            }
        }
        p = eol + 2;
    }
    return 0;
}

static bool json_str(const char *body, const char *key, char *out, size_t cap)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(body, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == ':') p++;
    if (*p != '"') return false;
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < cap) {
        if (*p == '\\' && *(p + 1)) p++;
        out[o++] = *p++;
    }
    out[o] = '\0';
    return true;
}

static bool json_bool(const char *body, const char *key, bool def)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(body, pat);
    if (!p) return def;
    p += strlen(pat);
    while (*p == ' ' || *p == ':') p++;
    return (p[0] == 't' && p[1] == 'r' && p[2] == 'u' && p[3] == 'e');
}

static bool json_int(const char *body, const char *key, int *out)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(body, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == ':') p++;
    *out = (int)strtol(p, NULL, 10);
    return true;
}

static void send_response(int cfd, int status, const char *content_type, const char *body)
{
    char head[512];
    int hn = snprintf(head, sizeof(head),
        "HTTP/1.1 %d OK\r\n"
        "Content-Type: %s; charset=utf-8\r\n"
        "Cache-Control: no-store, no-cache, must-revalidate\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type\r\n"
        "Connection: close\r\n"
        "Content-Length: %zu\r\n\r\n",
        status, content_type, body ? strlen(body) : 0);
    if (hn > 0) send(cfd, head, (size_t)hn, 0);
    if (body) send(cfd, body, strlen(body), 0);
}

static void handle_client(int cfd)
{
    char *buf = (char *)malloc(RECV_BUF);
    if (!buf) { close(cfd); return; }
    // 串行服务：给每个连接设接收超时，避免半连接/慢速客户端把整段 accept 循环拖死。
    struct timeval rtv;
    rtv.tv_sec = 3; rtv.tv_usec = 0;
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    int total = 0;
    const char *sep = NULL;

    while (total < RECV_BUF && !(sep = find_sep(buf, (size_t)total))) {
        int r = recv(cfd, buf + total, RECV_BUF - total, 0);
        if (r < 0) { logf("  [recv] errno=%d\n", errno); break; }
        if (r == 0) break;
        total += r;
    }

    char method[16] = {0};
    char path[256] = {0};
    char *body = NULL;
    size_t body_len = 0;

    if (total > 0) {
        sscanf(buf, "%15s %255s", method, path);
        if (sep) {
            size_t head_len = (size_t)(sep - buf);
            size_t cl = parse_content_length(buf, head_len);
            body = (char *)sep + 4;
            body_len = (size_t)(buf + total - body);
            while (cl > 0 && body_len < cl && total < RECV_BUF) {
                int r = recv(cfd, buf + total, RECV_BUF - total, 0);
                if (r < 0) { logf("  [recv-body] errno=%d\n", errno); break; }
                if (r == 0) break;
                total += r;
                body_len = (size_t)(buf + total - body);
            }
            if (cl > 0 && body_len > cl) body_len = cl;
        }
        logf("  [req] %s %s body_len=%zu\n", method, path, body_len);
    }

    char resp[RECV_BUF];
    const char *ctype = "application/json";
    int status = 200;

    if (strcmp(method, "OPTIONS") == 0) {
        send_response(cfd, 200, ctype, "{\"status\":\"ok\"}");
    } else if (strcmp(method, "GET") == 0 && (strcmp(path, "/") == 0 || strncmp(path, "/?", 2) == 0)) {
        send_response(cfd, 200, "text/html", WEB_PAGE);
    } else if (strcmp(method, "GET") == 0 && strncmp(path, "/api/tasks", 10) == 0) {
        store_tasks_json(resp, sizeof(resp));
        send_response(cfd, 200, ctype, resp);
    } else if (strcmp(method, "GET") == 0 && strncmp(path, "/api/files", 10) == 0) {
        store_refresh_files();
        store_files_json(resp, sizeof(resp));
        send_response(cfd, 200, ctype, resp);
    } else if (strcmp(method, "GET") == 0 && strncmp(path, "/api/priv", 9) == 0) {
        priv_probe(resp, sizeof(resp));
        send_response(cfd, 200, ctype, resp);
    } else if (strcmp(method, "GET") == 0 && strncmp(path, "/api/diag", 9) == 0) {
        send_response(cfd, 200, ctype, ui_diag_json());
    } else if (strcmp(method, "GET") == 0 && strncmp(path, "/api/rate", 9) == 0) {
        long long bps = 0; uint64_t wn = 0, wus = 0;
        dl_get_rate_stats(&bps, &wn, &wus);
        snprintf(resp, sizeof(resp), "{\"rate\":%lld,\"wait_n\":%llu,\"wait_us\":%llu}", bps,
                 (unsigned long long)wn, (unsigned long long)wus);
        send_response(cfd, 200, ctype, resp);
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/add", 4) == 0) {
        char url[512] = {0}, name[256] = {0};
        if (body) { json_str(body, "url", url, sizeof(url)); json_str(body, "name", name, sizeof(name)); }
        bool install = body ? json_bool(body, "install", false) : false;
        int id = -1;
        bool dup = false;
        if (url[0]) {
            int d = store_active_task_by_url(url);
            if (d >= 0) { id = d; dup = true; }
            else        id = store_add_task(url, name, install);
        }
        if (id >= 0) snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"id\":%d,\"duplicated\":%s}", id, dup ? "true" : "false");
        else snprintf(resp, sizeof(resp), "{\"status\":\"error\",\"msg\":\"queue full\"}");
        send_response(cfd, 200, ctype, resp);
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/delete", 11) == 0) {
        char p[512] = {0};
        if (body) json_str(body, "path", p, sizeof(p));
        priv_unjail_once();
        bool ok = store_delete_file(p);
        snprintf(resp, sizeof(resp), "{\"status\":\"%s\",\"errno\":%d}", ok ? "ok" : "error", store_last_errno());
        send_response(cfd, 200, ctype, resp);
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/rename", 11) == 0) {
        char p[512] = {0}, n[256] = {0};
        if (body) { json_str(body, "path", p, sizeof(p)); json_str(body, "name", n, sizeof(n)); }
        priv_unjail_once();
        bool ok = store_rename_file(p, n);
        snprintf(resp, sizeof(resp), "{\"status\":\"%s\",\"errno\":%d}", ok ? "ok" : "error", store_last_errno());
        send_response(cfd, 200, ctype, resp);
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/install", 12) == 0) {
        char p[512] = {0};
        if (body) json_str(body, "path", p, sizeof(p));
        bool bad = !p[0] || strncmp(p, DL_DOWNLOAD_DIR, strlen(DL_DOWNLOAD_DIR)) != 0 || strstr(p, "..") != NULL;
        struct stat st;
        if (!bad && stat(p, &st) != 0) bad = true;
        if (!bad && !S_ISREG(st.st_mode)) bad = true;
        char im[256] = {0};
        int ir = bad ? -1 : installer_submit(p, im, sizeof(im));
        // 去掉回包文本里的双引号，避免破坏 JSON
        for (char *q = im; *q; ++q) if (*q == '"') *q = ' ';
        if (ir == 0) snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"result\":\"%s\"}", im);
        else         snprintf(resp, sizeof(resp), "{\"status\":\"error\",\"rc\":%d,\"result\":\"%s\"}", ir, im);
        send_response(cfd, 200, ctype, resp);
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/tasks/delete", 17) == 0) {
        int id = -1;
        if (body) json_int(body, "id", &id);
        bool ok = store_delete_task(id);
        snprintf(resp, sizeof(resp), "{\"status\":\"%s\"}", ok ? "ok" : "error");
        send_response(cfd, 200, ctype, resp);
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/tasks/retry", 16) == 0) {
        int id = -1;
        if (body) json_int(body, "id", &id);
        bool ok = store_retry_task(id);
        snprintf(resp, sizeof(resp), "{\"status\":\"%s\"}", ok ? "ok" : "error");
        send_response(cfd, 200, ctype, resp);
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/tasks/pause", 17) == 0) {
        int id = -1;
        if (body) json_int(body, "id", &id);
        bool ok = store_pause_task(id);
        snprintf(resp, sizeof(resp), "{\"status\":\"%s\"}", ok ? "ok" : "error");
        send_response(cfd, 200, ctype, resp);
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/tasks/resume", 18) == 0) {
        int id = -1;
        if (body) json_int(body, "id", &id);
        bool ok = store_resume_task(id);
        snprintf(resp, sizeof(resp), "{\"status\":\"%s\"}", ok ? "ok" : "error");
        send_response(cfd, 200, ctype, resp);
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/tasks/clear", 16) == 0) {
        int n = store_clear_finished();
        snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"removed\":%d}", n);
        send_response(cfd, 200, ctype, resp);
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/rate", 9) == 0) {
        int bps = 0;
        if (body) json_int(body, "rate", &bps);
        if (bps < 0) bps = 0;
        dl_set_rate_limit((long long)bps);
        snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"rate\":%d}", bps);
        send_response(cfd, 200, ctype, resp);
    } else {
        send_response(cfd, 404, ctype, "{\"status\":\"not found\"}");
    }

    close(cfd);
    free(buf);
    (void)status;
}

static void *server_thread(void *arg)
{
    (void)arg;
    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    logf("socket_rc=0x%X\n", sfd);
    if (sfd < 0) return NULL;

    int one = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(LISTEN_PORT);

    int br = bind(sfd, (struct sockaddr *)&addr, sizeof(addr));
    logf("bind_rc=0x%X\n", br);
    int lr = listen(sfd, 5);
    logf("listen_rc=0x%X port=%d\n", lr, LISTEN_PORT);

    for (;;) {
        struct sockaddr_in caddr;
        socklen_t clen = sizeof(caddr);
        int cfd = accept(sfd, (struct sockaddr *)&caddr, &clen);
        if (cfd < 0) { logf("accept_rc=0x%X\n", cfd); continue; }
        char cip[32] = {0};
        inet_ntop(AF_INET, &caddr.sin_addr, cip, sizeof(cip));
        logf("  [accept] client=%s cfd=%d\n", cip, cfd);
        handle_client(cfd);
    }
    return NULL;
}

void server_start(void)
{
    { FILE *w = fopen("/data/dl_downloader.txt", "w"); if (w) fclose(w); }
    OrbisPthread th;
    OrbisPthreadAttr attr;
    scePthreadAttrInit(&attr);
    scePthreadAttrSetdetachstate(&attr, ORBIS_PTHREAD_CREATE_JOINABLE);
    scePthreadAttrSetstacksize(&attr, WORKER_STACK);
    if (scePthreadCreate(&th, &attr, (void *)server_thread, NULL, "dlserver") != 0)
        logf("server thread create fail\n");
    scePthreadAttrDestroy(&attr);
}
