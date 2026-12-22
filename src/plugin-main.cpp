// plugin-main.cpp —— 模块入口
#include <obs-module.h>

#ifdef APOE_WITH_EDITOR
#include <obs-frontend-api.h>

#include <QTimer>

#include <string>

#include "editor/editor.hpp"

// 由 obs_prproj_source.cpp 提供：最近一次成功载入的工程
bool apoe_last_project(std::string &proj, std::string &media_root, std::string &proxy_dir);


// OBS 前端 API 并不是每个构建都导出给插件（平板 Termux 版就没导出
// obs_frontend_add_tools_menu_item）。直接调用它会让整个插件 dlopen 失败，
// 连源一起没了。所以运行时找符号：找不到就只少一个菜单项。
#ifdef _WIN32
#include <windows.h>
static void *apoe_front_menu_sym()
{
    HMODULE h = GetModuleHandleA("obs-frontend-api.dll");
    if (!h)
        h = GetModuleHandleA(nullptr);
    return h ? (void *)GetProcAddress(h, "obs_frontend_add_tools_menu_item") : nullptr;
}
#else
#include <dlfcn.h>
static void *apoe_front_menu_sym()
{
    void *s = dlsym(RTLD_DEFAULT, "obs_frontend_add_tools_menu_item");
    if (!s) {
        void *h = dlopen("libobs-frontend-api.so.0", RTLD_LAZY);
        if (!h)
            h = dlopen("libobs-frontend-api.so", RTLD_LAZY);
        if (h)
            s = dlsym(h, "obs_frontend_add_tools_menu_item");
    }
    return s;
}
#endif
typedef void (*apoe_front_menu_fn)(const char *, void (*)(void *), void *);

static void apoe_open_editor_cb(void *)
{
    std::string p, m, x;
    apoe_last_project(p, m, x);
    apoe::open_editor(p.c_str(), m.c_str(), x.c_str());
}
#endif

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-prproj-source", "zh-CN")

extern obs_source_info prproj_source_info;

bool obs_module_load(void)
{
    obs_register_source(&prproj_source_info);
#ifdef APOE_WITH_EDITOR
    // 两个入口：工具菜单（官方 API）+ 源右键菜单（Qt 事件过滤器注入，见 editor.cpp）
    if (void *sym = apoe_front_menu_sym())
        ((apoe_front_menu_fn)sym)("APOE 剪辑编辑器…", apoe_open_editor_cb, nullptr);
    else
        blog(LOG_WARNING, "[prproj] 宿主没导出 obs_frontend_add_tools_menu_item："
                          "工具菜单不出现，源右键菜单仍可用");
    apoe::install_source_menu_hook();
    // 调试用：APOE_AUTO_EDITOR=1 时载入后自动弹编辑器（默认不开，不设环境变量就没这行为）
    if (qEnvironmentVariableIsSet("APOE_AUTO_EDITOR"))
        QTimer::singleShot(3000, [] { apoe::open_editor("", "", ""); });
    blog(LOG_INFO, "[prproj] 剪辑编辑器：工具菜单 + 源右键菜单 已就位");
#endif
    blog(LOG_INFO, "[prproj] 插件载入成功（libobs API %d）", LIBOBS_API_MAJOR_VER);
    return true;
}

void obs_module_unload(void) { blog(LOG_INFO, "[prproj] 插件卸载"); }

const char *obs_module_description(void)
{
    return "APOE · Adobe Premiere OBS Edition —— 直接播放 .prproj 时间轴";
}
