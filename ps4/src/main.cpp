#include "config.h"
#include "store.h"
#include "download.h"
#include "server.h"
#include "priv.h"
#include "ui.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>

#include <orbis/Sysmodule.h>
#include <orbis/Net.h>
#include <orbis/Http.h>
#include <orbis/Ssl.h>
#include <orbis/libkernel.h>

#define NET_POOLSIZE   (4 * 1024)

static int gPool = 0, gSsl = 0, gHttp = 0;

static int net_init(void)
{
    if (sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET)  < 0) return -1;
    if (sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_HTTP) < 0) return -1;
    if (sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SSL)   < 0) return -1;

    if (sceNetInit() < 0) return -1;

    gPool = sceNetPoolCreate("dlpool", NET_POOLSIZE, 0);
    if (gPool < 0) return -1;
    gSsl = sceSslInit(SSL_POOLSIZE);
    if (gSsl < 0) return -1;
    gHttp = sceHttpInit(gPool, gSsl, LIBHTTP_POOLSIZE);
    if (gHttp < 0) return -1;
    return 0;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    boot_log("[boot] main enter\n");

    int nr = net_init();
    boot_log("[boot] net_init rc=%d\n", nr);
    if (nr < 0) {
        for (;;) {}
    }

    store_init();
    boot_log("[boot] store_init done\n");

    priv_unjail_once();
    boot_log("[boot] priv_unjail_once done\n");

    download_set_http(gHttp);
    boot_log("[boot] download_set_http done\n");

    download_start();
    boot_log("[boot] download_start done\n");

    server_start();
    boot_log("[boot] server_start done\n");

    boot_log("[boot] ui_init call\n");
    if (ui_init()) {
        boot_log("[boot] ui_init ok -> ui_loop\n");
        ui_loop();
    } else {
        boot_log("[boot] ui_init returned false\n");
    }

    for (;;) {}
    return 0;
}
