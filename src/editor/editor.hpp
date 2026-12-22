// editor.hpp —— APOE 剪辑编辑器窗口（仿 Premiere 布局）
//
// 入口有两个：源属性对话框里的「剪辑编辑器…」按钮，和 OBS「工具」菜单。
// 窗口本身是纯 Qt，工作在主线程；取帧渲染放后台线程，避免 4K 工程把 UI 冻住。
#pragma once

namespace apoe {

// 打开（已开则复用并前置）。project_path 允许为空：此时只开空窗口，用「工程 → 打开工程…」选文件。
void open_editor(const char *project_path, const char *media_root, const char *proxy_dir);

// 往「场景里源的右键菜单」注入一项「剪辑编辑器…」
// OBS 本身没有这个扩展点，靠 QApplication 级事件过滤器在 QMenu 弹出时补一项
// （判定依据：菜单里同时有「属性」和「滤镜」）
void install_source_menu_hook();

}  // namespace apoe
