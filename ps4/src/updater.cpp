#include "updater.hpp"
#include "status_log.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <orbis/libkernel.h>
#include <orbis/_types/http.h>
#include <orbis/_types/pad.h>
#include <sys/stat.h>

namespace updater {

static int32_t (*fn_NetInit)() = nullptr;
static int32_t (*fn_NetPoolCreate)(const char*, int32_t, int32_t) = nullptr;
static int32_t (*fn_SslInit)(size_t) = nullptr;
static int32_t (*fn_HttpInit)(int32_t, int32_t, size_t) = nullptr;
static int32_t (*fn_CreateTmpl)(int32_t, const char*, int32_t, int32_t) = nullptr;
static int32_t (*fn_SetSslCb)(int32_t, OrbisHttpsCallback, void*) = nullptr;
static int32_t (*fn_SetAutoRedir)(int32_t, int32_t) = nullptr;
static int32_t (*fn_SetHdrMax)(int32_t, uint32_t) = nullptr;
static int32_t (*fn_SetConnTO)(int32_t, uint32_t) = nullptr;
static int32_t (*fn_SetRecvTO)(int32_t, uint32_t) = nullptr;
static int32_t (*fn_SetSendTO)(int32_t, uint32_t) = nullptr;
static int32_t (*fn_SetResTO)(int32_t, uint32_t) = nullptr;
static int32_t (*fn_CreateConn)(int32_t, const char*, bool) = nullptr;
static int32_t (*fn_CreateReq)(int32_t, int32_t, const char*, uint64_t) = nullptr;
static int32_t (*fn_SendReq)(int32_t, const void*, size_t) = nullptr;
static int32_t (*fn_StatusCode)(int32_t, int32_t*) = nullptr;
static int32_t (*fn_ReadData)(int32_t, void*, uint32_t) = nullptr;
static int32_t (*fn_DelReq)(int32_t) = nullptr;
static int32_t (*fn_DelConn)(int32_t) = nullptr;
static int32_t (*fn_DelTmpl)(int32_t) = nullptr;
static int32_t (*fn_AppInstInit)() = nullptr;
static int32_t (*fn_AppInstPkg)(const char*, void*) = nullptr;
static int32_t (*fn_UserInit)(void*) = nullptr;
static int32_t (*fn_UserGet)(int32_t*) = nullptr;
static int32_t (*fn_PadInit)() = nullptr;
static int32_t (*fn_PadOpen)(int32_t, int32_t, int32_t, void*) = nullptr;
static int32_t (*fn_PadRead)(int32_t, OrbisPadData*) = nullptr;

static int32_t g_net_pool = -1;
static int32_t g_ssl_ctx = -1;
static int32_t g_http_ctx = -1;
static int32_t g_pad = -1;
static bool g_ready = false;

static int32_t ssl_skip_cb(int32_t, uint32_t, void* const[], int32_t, void*) { return 0; }

static int32_t load_mod(const char* name) {
    char p[128];
    std::snprintf(p, sizeof(p), "/system/common/lib/%s", name);
    int32_t m = static_cast<int32_t>(sceKernelLoadStartModule(p, 0, nullptr, 0, nullptr, nullptr));
    if (m < 0) m = static_cast<int32_t>(sceKernelLoadStartModule(name, 0, nullptr, 0, nullptr, nullptr));
    return m;
}

bool init() {
    int32_t mNet = load_mod("libSceNet.sprx");
    int32_t mSsl = load_mod("libSceSsl.sprx");
    int32_t mHttp = load_mod("libSceHttp.sprx");
    int32_t mInst = load_mod("libSceAppInstUtil.sprx");
    if (mInst < 0) mInst = static_cast<int32_t>(sceKernelLoadStartModule("/system/priv/lib/libSceAppInstUtil.sprx", 0, nullptr, 0, nullptr, nullptr));
    int32_t mUser = load_mod("libSceUserService.sprx");
    int32_t mPad = load_mod("libScePad.sprx");

    if (mUser >= 0) {
        sceKernelDlsym(mUser, "sceUserServiceInitialize", (void**)&fn_UserInit);
        sceKernelDlsym(mUser, "sceUserServiceGetInitialUser", (void**)&fn_UserGet);
        if (fn_UserInit) fn_UserInit(nullptr);
    }
    if (mPad >= 0) {
        sceKernelDlsym(mPad, "scePadInit", (void**)&fn_PadInit);
        sceKernelDlsym(mPad, "scePadOpen", (void**)&fn_PadOpen);
        sceKernelDlsym(mPad, "scePadReadState", (void**)&fn_PadRead);
        if (fn_PadInit && fn_PadOpen && fn_PadInit() == 0) {
            int32_t uid = 0;
            if (fn_UserGet && fn_UserGet(&uid) == 0) g_pad = fn_PadOpen(uid, 0, 0, nullptr);
        }
    }
    if (mInst >= 0) {
        sceKernelDlsym(mInst, "sceAppInstUtilInitialize", (void**)&fn_AppInstInit);
        sceKernelDlsym(mInst, "sceAppInstUtilAppInstallPkg", (void**)&fn_AppInstPkg);
        if (fn_AppInstInit) fn_AppInstInit();
    }
    if (mNet < 0 || mSsl < 0 || mHttp < 0) { app_log::log("[upd] mod fail %d %d %d", mNet, mSsl, mHttp); return false; }
    sceKernelDlsym(mNet, "sceNetInit", (void**)&fn_NetInit);
    sceKernelDlsym(mNet, "sceNetPoolCreate", (void**)&fn_NetPoolCreate);
    sceKernelDlsym(mSsl, "sceSslInit", (void**)&fn_SslInit);
    sceKernelDlsym(mHttp, "sceHttpInit", (void**)&fn_HttpInit);
    sceKernelDlsym(mHttp, "sceHttpCreateTemplate", (void**)&fn_CreateTmpl);
    sceKernelDlsym(mHttp, "sceHttpsSetSslCallback", (void**)&fn_SetSslCb);
    sceKernelDlsym(mHttp, "sceHttpSetAutoRedirect", (void**)&fn_SetAutoRedir);
    sceKernelDlsym(mHttp, "sceHttpSetResponseHeaderMaxSize", (void**)&fn_SetHdrMax);
    sceKernelDlsym(mHttp, "sceHttpSetConnectTimeOut", (void**)&fn_SetConnTO);
    sceKernelDlsym(mHttp, "sceHttpSetRecvTimeOut", (void**)&fn_SetRecvTO);
    sceKernelDlsym(mHttp, "sceHttpSetSendTimeOut", (void**)&fn_SetSendTO);
    sceKernelDlsym(mHttp, "sceHttpSetResolveTimeOut", (void**)&fn_SetResTO);
    sceKernelDlsym(mHttp, "sceHttpCreateConnectionWithURL", (void**)&fn_CreateConn);
    sceKernelDlsym(mHttp, "sceHttpCreateRequestWithURL", (void**)&fn_CreateReq);
    sceKernelDlsym(mHttp, "sceHttpSendRequest", (void**)&fn_SendReq);
    sceKernelDlsym(mHttp, "sceHttpGetStatusCode", (void**)&fn_StatusCode);
    sceKernelDlsym(mHttp, "sceHttpReadData", (void**)&fn_ReadData);
    sceKernelDlsym(mHttp, "sceHttpDeleteRequest", (void**)&fn_DelReq);
    sceKernelDlsym(mHttp, "sceHttpDeleteConnection", (void**)&fn_DelConn);
    sceKernelDlsym(mHttp, "sceHttpDeleteTemplate", (void**)&fn_DelTmpl);
    if (!fn_NetPoolCreate || !fn_SslInit || !fn_HttpInit || !fn_CreateTmpl || !fn_CreateConn || !fn_CreateReq || !fn_SendReq || !fn_ReadData) return false;
    if (fn_NetInit) fn_NetInit();
    g_net_pool = fn_NetPoolCreate("updater_net", 64 * 1024, 0);
    g_ssl_ctx = fn_SslInit(256 * 1024);
    if (g_net_pool < 0 || g_ssl_ctx < 0) { app_log::log("[upd] init fail pool=%d ssl=%d", g_net_pool, g_ssl_ctx); return false; }
    g_http_ctx = fn_HttpInit(g_net_pool, g_ssl_ctx, 256 * 1024);
    g_ready = (g_http_ctx >= 0);
    return g_ready;
}

static int http_get_to_file(const char* url, const char* path, char* mem_buf, size_t mem_max) {
    if (!g_ready) return -1;
    int32_t tmpl = fn_CreateTmpl(g_http_ctx, "PS4USBNet/1.0", ORBIS_HTTP_VERSION_1_1, 1);
    if (tmpl < 0) return -2;
    if (fn_SetSslCb) fn_SetSslCb(tmpl, ssl_skip_cb, nullptr);
    if (fn_SetAutoRedir) fn_SetAutoRedir(tmpl, 1);
    if (fn_SetHdrMax) fn_SetHdrMax(tmpl, 65536);
    if (fn_SetResTO) fn_SetResTO(tmpl, 5000000);
    if (fn_SetConnTO) fn_SetConnTO(tmpl, 5000000);
    if (fn_SetSendTO) fn_SetSendTO(tmpl, 5000000);
    if (fn_SetRecvTO) fn_SetRecvTO(tmpl, 5000000);
    int32_t conn = fn_CreateConn(tmpl, url, true);
    if (conn < 0) app_log::log("[upd] conn err=0x%x", conn);
    int32_t req = (conn >= 0) ? fn_CreateReq(conn, ORBIS_METHOD_GET, url, 0) : -1;
    if (conn >= 0 && req < 0) app_log::log("[upd] req err=0x%x", req);
    int32_t src = (req >= 0) ? fn_SendReq(req, nullptr, 0) : -1;
    if (req >= 0 && src != 0) app_log::log("[upd] send err=0x%x", src);
    int total = -1;
    if (req >= 0 && src == 0) {
        int32_t st = 0;
        if (fn_StatusCode) fn_StatusCode(req, &st);
        if (st == 200) {
            uint8_t buf[16384];
            total = 0;
            FILE* fp = path ? std::fopen(path, "wb") : nullptr;
            if (!path || fp) {
                while (true) {
                    int32_t n = fn_ReadData(req, buf, sizeof(buf));
                    if (n <= 0) break;
                    if (fp) std::fwrite(buf, 1, static_cast<size_t>(n), fp);
                    else if (mem_buf && static_cast<size_t>(total) + n < mem_max) {
                        std::memcpy(mem_buf + total, buf, static_cast<size_t>(n));
                    }
                    total += n;
                }
                if (mem_buf && static_cast<size_t>(total) < mem_max) mem_buf[total] = '\0';
                if (fp) std::fclose(fp);
            } else total = -4;
        } else {
            app_log::log("[upd] HTTP status %d", st);
            total = -3;
        }
    }
    if (req >= 0 && fn_DelReq) fn_DelReq(req);
    if (conn >= 0 && fn_DelConn) fn_DelConn(conn);
    if (fn_DelTmpl) fn_DelTmpl(tmpl);
    return total;
}

int check_latest_build() {
    char buf[64] = {};
    int n = http_get_to_file("https://github.com/haider1544/ps4-usb-net/releases/download/latest/version.txt", nullptr, buf, sizeof(buf));
    if (n <= 0) { app_log::log("[upd] check failed n=%d", n); return -1; }
    app_log::log("[upd] remote=%s", buf);
    return std::atoi(buf);
}

bool download_and_install(int target_build) {
    mkdir("/data/pkg", 0777);
    const char* out = "/data/pkg/PS4USBNet.pkg";
    app_log::log("[upd] Downloading build #%d...", target_build);
    int n = http_get_to_file("https://github.com/haider1544/ps4-usb-net/releases/download/latest/PS4USBNet.pkg", out, nullptr, 0);
    if (n <= 0) { app_log::log("[upd] Download failed (%d)", n); return false; }
    app_log::log("[upd] Saved %d KB to %s", n / 1024, out);
    if (!fn_AppInstPkg) { app_log::log("[upd] AppInstPkg missing; install from Package Installer"); return false; }
    int32_t rc = fn_AppInstPkg(out, nullptr);
    app_log::log("[upd] Install rc=0x%x", rc);
    return rc == 0;
}

bool is_cross_pressed() {
    if (g_pad < 0 || !fn_PadRead) return false;
    OrbisPadData d{};
    if (fn_PadRead(g_pad, &d) != 0) return false;
    return (d.buttons & ORBIS_PAD_BUTTON_CROSS) != 0;
}

} // namespace updater

bool updater::is_triangle_pressed() {
    if (g_pad < 0 || !fn_PadRead) return false;
    OrbisPadData d{};
    if (fn_PadRead(g_pad, &d) != 0) return false;
    return (d.buttons & ORBIS_PAD_BUTTON_TRIANGLE) != 0;
}
