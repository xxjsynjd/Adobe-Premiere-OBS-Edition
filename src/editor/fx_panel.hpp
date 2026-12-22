#pragma once
// 编辑器里的「效果插件」面板：扫目录、勾选、排序、决定挂在哪一步。
#include <QImage>
#include <QWidget>
#include <functional>

namespace apoe {
namespace editor {

// grab_frame: 拿当前时间轴那一帧（RGBA8888），给「试跑一帧」用；拿不到返回 false。
QWidget *make_fx_panel(QWidget *parent, std::function<bool(QImage &)> grab_frame);

}  // namespace editor
}  // namespace apoe
