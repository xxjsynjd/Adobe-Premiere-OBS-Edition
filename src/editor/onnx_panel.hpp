#pragma once
// 编辑器里的「ONNX 推理」面板（面向电脑：CPU / CUDA / TensorRT / DirectML）
#include <QImage>
#include <QWidget>
#include <functional>

namespace apoe {
namespace editor {

// grab_frame: 拿当前时间轴那一帧（RGBA8888）。返回 false 表示现在拿不到。
QWidget *make_onnx_panel(QWidget *parent, std::function<bool(QImage &)> grab_frame);

}  // namespace editor
}  // namespace apoe
