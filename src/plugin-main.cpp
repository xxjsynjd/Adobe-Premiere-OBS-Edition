// plugin-main.cpp —— 模块入口
#include <obs-module.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-prproj-source", "zh-CN")

extern obs_source_info prproj_source_info;

bool obs_module_load(void)
{
    obs_register_source(&prproj_source_info);
    blog(LOG_INFO, "[prproj] 插件载入成功（libobs API %d）", LIBOBS_API_MAJOR_VER);
    return true;
}

void obs_module_unload(void) { blog(LOG_INFO, "[prproj] 插件卸载"); }

const char *obs_module_description(void)
{
    return "APOE · Adobe Premiere OBS Edition —— 直接播放 .prproj 时间轴";
}
