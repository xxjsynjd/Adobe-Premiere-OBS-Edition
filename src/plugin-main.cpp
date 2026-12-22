// plugin-main.cpp —— 模块入口
#include <obs-module.h>

#ifdef APOE_WITH_EDITOR
#include <obs-frontend-api.h>

#include <string>

#include "editor/editor.hpp"

// 由 obs_prproj_source.cpp 提供：最近一次成功载入的工程
bool apoe_last_project(std::string &proj, std::string &media_root, std::string &proxy_dir);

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
    obs_frontend_add_tools_menu_item("APOE 剪辑编辑器…", apoe_open_editor_cb, nullptr);
    apoe::install_source_menu_hook();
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
