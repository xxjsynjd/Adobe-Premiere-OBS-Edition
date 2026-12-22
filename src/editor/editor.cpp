// editor.cpp —— APOE 剪辑编辑器（仿 Premiere 的四面板窗口）
//
// 布局（PR 默认工作区思路）：
//   中央 节目面板 ｜ 左 dock 效果面板 ｜ 右 dock 效果控件 ｜ 下 dock 时间轴
// 菜单：工程(=PR 文件) 编辑 图层 剪辑 序列项目 工具 窗口
//
// 取帧走 compose_frame，4K 工程单帧要几秒，所以放后台线程：
// UI 只投"最新请求"，渲染完再回主线程画，绝不阻塞事件循环。
#include "editor.hpp"

#include <obs-module.h>

#include "../compose.hpp"
#include "onnx_panel.hpp"
#include "fx_panel.hpp"
#include "clip_fx.hpp"
#include "fx_param_widgets.hpp"

#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QShortcut>
#include <QAction>
#include <algorithm>
#include <cmath>
#include <functional>
#include <set>
#include <sstream>
#include <QActionGroup>
#include <QApplication>
#include <QGuiApplication>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QImage>
#include <QLabel>
#include <QDrag>
#include <QListWidget>
#include <QRegularExpression>
#include <QToolButton>
#include <QPixmap>
#include <QMainWindow>
#include <QMenu>
#include <QKeyEvent>
#include <QMenuBar>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QSlider>
#include <QSplitter>
#include <QStatusBar>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QWidget>
#include <QWheelEvent>

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

// 由 obs_prproj_source.cpp 提供（全局链接，注意在 namespace 外声明）
bool apoe_last_project(std::string &proj, std::string &media_root, std::string &proxy_dir);

namespace apoe {
namespace {

const char *kBg = "#232323";
const char *kPanel = "#1e1e1e";
const char *kHeader = "#2d2d2d";
const char *kText = "#d8d8d8";
const char *kAccent = "#4a90d9";

QString timecode(double sec, double fps) {
    if (sec < 0)
        sec = 0;
    int total = (int)(sec * fps + 0.5);
    int f = total % (int)(fps > 0 ? fps : 30);
    int s = (total / (int)(fps > 0 ? fps : 30)) % 60;
    int m = (int)(sec / 60.0) % 60;
    int h = (int)(sec / 3600.0);
    return QString("%1:%2:%3:%4")
        .arg(h, 2, 10, QChar('0'))
        .arg(m, 2, 10, QChar('0'))
        .arg(s, 2, 10, QChar('0'))
        .arg(f, 2, 10, QChar('0'));
}

// ───────────────────────── 节目面板 ─────────────────────────
class ProgramMonitor : public QWidget {
public:
    QImage frame;
    QString status = QStringLiteral("等待载入工程");
    double t = 0;

    void setFrame(const QImage &img, double at) {
        frame = img;
        t = at;
        update();
    }
    void setStatus(const QString &s) {
        status = s;
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), QColor("#111111"));
        if (!frame.isNull()) {
            QSizeF scaled = frame.size().scaled(size(), Qt::KeepAspectRatio);
            QRectF r(QPointF((width() - scaled.width()) / 2.0, (height() - scaled.height()) / 2.0),
                     scaled);
            p.setRenderHint(QPainter::SmoothPixmapTransform, true);
            p.drawImage(r, frame);
            p.setPen(QColor("#3a3a3a"));
            p.drawRect(r);
        }
        // 左下角状态角标
        p.setPen(QColor(kText));
        QFont f = font();
        f.setPointSizeF(f.pointSizeF() + 1);
        p.setFont(f);
        p.fillRect(QRect(8, height() - 26, qMin(width() - 16, 420), 20), QColor(0, 0, 0, 130));
        p.drawText(QRect(14, height() - 26, width() - 20, 20), Qt::AlignLeft | Qt::AlignVCenter, status);
    }
};

// ───────────── 左「效果面板」：可以往效果控件 / 时间轴片段上拖 ─────────────
class FxLibList : public QListWidget {
public:
    explicit FxLibList(QWidget *parent = nullptr) : QListWidget(parent) {
        setDragEnabled(true);
        setDragDropMode(QAbstractItemView::DragOnly);
        setDefaultDropAction(Qt::CopyAction);
    }

protected:
    void startDrag(Qt::DropActions) override {
        QListWidgetItem *it = currentItem();
        if (!it)
            return;
        QVariant v = it->data(Qt::UserRole);
        if (!v.isValid())          // 灰掉的「尚未实现」项拖不出去
            return;
        auto *mime = new QMimeData;
        mime->setData(QStringLiteral("application/x-apoe-fxlib"), v.toString().toUtf8());
        auto *drag = new QDrag(this);
        drag->setMimeData(mime);
        QPixmap pm(190, 26);
        pm.fill(QColor(45, 45, 48));
        QPainter pt(&pm);
        pt.setPen(QColor("#e8e8e8"));
        pt.drawText(pm.rect().adjusted(6, 0, -6, 0), Qt::AlignVCenter | Qt::AlignLeft,
                    pt.fontMetrics().elidedText(it->text(), Qt::ElideRight, 178));
        pt.end();
        drag->setPixmap(pm);
        drag->setHotSpot(QPoint(8, 13));
        drag->exec(Qt::CopyAction);
    }
};

// ───────────────────────── 时间轴 ─────────────────────────
class TimelineView : public QWidget {
public:
    TimelineView() {
        setAcceptDrops(true);
        setFocusPolicy(Qt::StrongFocus);
    }

    pr::Timeline *tl = nullptr;
    double pos = 0;
    double pps = 40.0;  // 像素/秒
    int sel = -1;       // 主选（效果控件跟着它走）
    std::set<int> selSet;  // 多选（Ctrl 点 / Shift 连选）
    int selAudio = -1;
    bool audioLinked = true;  // 音视频"链接"：选视频时音频跟着选，解绑后各选各的
    int trackH = 30;
    int headW = 104;
    int rulerH = 24;

    std::function<void(double)> onSeek;
    std::function<void(int)> onSelect;
    std::function<void(const std::set<int> &)> onSelectMulti;
    // 效果插件拖到片段上：(片段序号, mime 内容)
    std::function<void(int, const std::string &)> onDropFx;
    // 左「效果面板」的内置效果拖到片段上：(片段序号, motion/opacity/timewarp)
    std::function<void(int, const std::string &)> onDropLib;
    // 编辑回调：(片段序号, 原开始, 原结束, 新开始, 新结束)
    std::function<void(int, double, double, double, double)> onEdit;
    std::function<void(int, bool)> onDelete;

    // 拖拽状态。拖动过程中只改这里的临时值，松手才落到 tl->clips 上——
    // 渲染线程一直在读 tl，边拖边写会读到半改的数据。
    enum DragMode { DragNone, DragMove, DragTrimL, DragTrimR };
    DragMode drag_ = DragNone;
    int dragIdx_ = -1;
    int tmpIdx = -1;
    double tmpS = 0, tmpE = 0;
    double dragPressT_ = 0, dragOrigS_ = 0, dragOrigE_ = 0;

    int vTracks() const {
        int n = 1;
        if (!tl)
            return n;
        for (const auto &c : tl->clips)
            n = qMax(n, c.track + 1);
        return qMax(n, 1);
    }
    int aTracks() const {
        if (!tl)
            return 0;
        int n = 0;
        for (const auto &a : tl->audio_clips)
            n = qMax(n, a.track + 1);
        return n;
    }
    int rows() const { return vTracks() + aTracks(); }

    QSize sizeHint() const override {
        double dur = tl ? qMax(1.0, tl->duration) : 10.0;
        return QSize(headW + (int)(dur * pps) + 40, rulerH + rows() * trackH + 4);
    }

    // 行号：视频轨从上往下 V(max)…V1，然后音频轨
    int rowOfVideo(int track) const { return vTracks() - 1 - track; }

    void refreshSize() {
        // 只 resize，不 setMinimumSize：否则时间轴内容的最小高度会被轨道数顶死，
        // QScrollArea 再把它传导成 dock 的最小高度，用户就压不下来了。
        // 滚动范围由 resize 出来的尺寸决定，够用。
        resize(sizeHint());
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), QColor(kPanel));
        if (!tl)
            return;
        const int V = vTracks(), A = aTracks();
        const int rowsN = V + A;
        const int x0 = headW;

        // 轨道行底纹
        for (int r = 0; r < rowsN; ++r) {
            int y = rulerH + r * trackH;
            p.fillRect(QRect(x0, y, width() - x0, trackH), QColor(r % 2 ? "#1b1b1b" : "#202020"));
            p.setPen(QColor("#2b2b2b"));
            p.drawLine(x0, y + trackH - 1, width(), y + trackH - 1);
        }

        // 轨道头
        p.fillRect(QRect(0, 0, headW, height()), QColor(kHeader));
        p.setPen(QColor("#3a3a3a"));
        p.drawLine(headW - 1, 0, headW - 1, height());
        p.setPen(QColor(kText));
        for (int r = 0; r < rowsN; ++r) {
            int y = rulerH + r * trackH;
            QString label;
            if (r < V)
                label = QString("V%1").arg(V - r);
            else
                label = QString("A%1").arg(r - V + 1);
            p.drawText(QRect(8, y, headW - 16, trackH), Qt::AlignLeft | Qt::AlignVCenter, label);
        }

        // 时间刻度
        p.fillRect(QRect(x0, 0, width() - x0, rulerH), QColor(kHeader));
        double dur = qMax(1.0, tl->duration);
        double step = 1.0;
        while (step * pps < 46)
            step *= (step < 5 ? 2 : 2.5);
        p.setPen(QColor("#7a7a7a"));
        for (double t = 0; t <= dur + 0.001; t += step) {
            int x = x0 + (int)(t * pps);
            p.drawLine(x, rulerH - 7, x, rulerH);
            p.setPen(QColor("#9a9a9a"));
            p.drawText(QRect(x + 3, 2, 70, rulerH - 2), Qt::AlignLeft | Qt::AlignVCenter,
                       timecode(t, tl->fps).left(8));
            p.setPen(QColor("#7a7a7a"));
        }

        // 视频片段
        for (int i = 0; i < (int)tl->clips.size(); ++i) {
            const auto &c = tl->clips[i];
            int r = rowOfVideo(c.track);
            if (r < 0)
                continue;
            if (c.deleted) {  // 删掉的片段画成半透明灰影，还能看见、能撤销
                QRect rc(x0 + (int)(c.start * pps), rulerH + r * trackH + 3,
                         qMax(6, (int)((c.end - c.start) * pps)), trackH - 6);
                p.fillRect(rc, QColor(90, 90, 90, 60));
                p.setPen(QPen(QColor("#555"), 1, Qt::DashLine));
                p.drawRect(rc);
                continue;
            }
            double cs = (i == tmpIdx && drag_ != DragNone) ? tmpS : c.start;
            double ce = (i == tmpIdx && drag_ != DragNone) ? tmpE : c.end;
            QRect rc(x0 + (int)(cs * pps), rulerH + r * trackH + 3,
                     qMax(6, (int)((ce - cs) * pps)), trackH - 6);
            const bool isSel = (i == sel) || selSet.count(i) > 0;
            QColor fill = c.is_text ? QColor("#7a5c2e") : QColor("#3c4a6b");
            if (isSel)
                fill = c.is_text ? QColor("#9a7438") : QColor("#4d6191");
            QPainterPath path;
            path.addRoundedRect(rc, 3, 3);
            p.fillPath(path, fill);
            p.setPen(isSel ? QColor("#e8e8e8") : QColor("#2b3242"));
            p.drawPath(path);
            p.setPen(QColor("#cdd6e8"));
            p.drawText(rc.adjusted(5, 0, -3, 0), Qt::AlignLeft | Qt::AlignVCenter,
                       QString::fromStdString(c.name()));
        }

        // 音频片段
        for (int j = 0; j < (int)tl->audio_clips.size(); ++j) {
            const auto &a = tl->audio_clips[j];
            int r = V + a.track;
            if (r >= rowsN)
                continue;
            QRect rc(x0 + (int)(a.start * pps), rulerH + r * trackH + 3,
                     qMax(6, (int)((a.end - a.start) * pps)), trackH - 6);
            QPainterPath path;
            path.addRoundedRect(rc, 3, 3);
            const bool aSel = (j == selAudio);
            p.fillPath(path, aSel ? QColor("#3f6b54") : QColor("#2f5040"));
            p.setPen(aSel ? QColor("#dff5e7") : QColor("#24402f"));
            p.drawPath(path);
            p.setPen(QColor("#bfe0cd"));
            p.drawText(rc.adjusted(5, 0, -3, 0), Qt::AlignLeft | Qt::AlignVCenter,
                       QString::fromStdString(a.name()));
        }

        // 播放头
        int px = x0 + (int)(pos * pps);
        p.setPen(QPen(QColor("#e05a5a"), 1));
        p.drawLine(px, 0, px, height());
        QPolygon tri;
        tri << QPoint(px - 5, 0) << QPoint(px + 5, 0) << QPoint(px, 9);
        p.setBrush(QColor("#e05a5a"));
        p.setPen(Qt::NoPen);
        p.drawPolygon(tri);
    }

    void mousePressEvent(QMouseEvent *e) override {
        if (!tl)
            return;
        QPointF pt = e->position();
        double t = (pt.x() - headW) / pps;
        t = qBound(0.0, t, qMax(0.0, tl->duration));
        int r = (int)((pt.y() - rulerH) / trackH);
        int V = vTracks();

        // 命中测试：视频区和音频区都要认
        int hit = -1, aHit = -1;
        if (pt.y() >= rulerH) {
            if (r >= 0 && r < V) {
                int track = V - 1 - r;
                for (int i = 0; i < (int)tl->clips.size(); ++i) {
                    const auto &c = tl->clips[i];
                    if (c.deleted)
                        continue;
                    if (c.track == track && t >= c.start && t < c.end) {
                        hit = i;
                        break;
                    }
                }
            } else if (r >= V && r < V + aTracks()) {
                int atrack = r - V;
                for (int j = 0; j < (int)tl->audio_clips.size(); ++j) {
                    const auto &a = tl->audio_clips[j];
                    if (a.track == atrack && t >= a.start && t < a.end) {
                        aHit = j;
                        break;
                    }
                }
            }
        }
        const bool ctrl = (e->modifiers() & Qt::ControlModifier) != 0;
        const bool shift = (e->modifiers() & Qt::ShiftModifier) != 0;
        const double frame = 1.0 / qMax(1.0, tl->fps);

        // 点音频：只动音频的选择（视频那边保持），音频没有拖动编辑
        if (aHit >= 0) {
            selAudio = (ctrl && selAudio == aHit) ? -1 : aHit;
            drag_ = DragNone;
            tmpIdx = -1;
            update();
            return;
        }

        if (hit >= 0) {
            if (ctrl) {
                if (selSet.count(hit))
                    selSet.erase(hit);
                else
                    selSet.insert(hit);
                sel = selSet.empty() ? -1 : *selSet.rbegin();
            } else if (shift && sel >= 0) {
                int lo = qMin(sel, hit), hi = qMax(sel, hit);
                int trk = tl->clips[sel].track;
                selSet.clear();
                for (int i = lo; i <= hi; ++i)
                    if (!tl->clips[i].deleted && tl->clips[i].track == trk)
                        selSet.insert(i);
                selSet.insert(hit);
                sel = hit;
            } else {
                selSet.clear();
                selSet.insert(hit);
                sel = hit;
            }
            // 链接：视频被选时，把时间对得上的音频也带上
            if (audioLinked && !ctrl && !shift) {
                selAudio = -1;
                const auto &c0 = tl->clips[hit];
                for (int j = 0; j < (int)tl->audio_clips.size(); ++j) {
                    const auto &a = tl->audio_clips[j];
                    if (qAbs(a.start - c0.start) < frame && qAbs(a.end - c0.end) < frame) {
                        selAudio = j;
                        break;
                    }
                }
            }
            if (onSelect)
                onSelect(sel);
            if (onSelectMulti)
                onSelectMulti(selSet);

            const auto &c = tl->clips[hit];
            double xL = headW + c.start * pps, xR = headW + c.end * pps;
            double px = pt.x();
            // 左右各 7px 是"拉边裁切"热区，中间是整体平移
            if (px - xL < 7 && px - xL > -3)
                drag_ = DragTrimL;
            else if (xR - px < 7 && xR - px > -3)
                drag_ = DragTrimR;
            else
                drag_ = DragMove;
            dragIdx_ = hit;
            tmpIdx = hit;
            tmpS = c.start;
            tmpE = c.end;
            dragPressT_ = t;
            dragOrigS_ = c.start;
            dragOrigE_ = c.end;
            setCursor(drag_ == DragMove ? Qt::SizeAllCursor : Qt::SizeHorCursor);
            update();
            return;  // 拖动时不挪播放头，免得画面乱跳
        }

        drag_ = DragNone;
        tmpIdx = -1;
        if (!ctrl) {
            selSet.clear();
            sel = -1;
            selAudio = -1;
            if (onSelect)
                onSelect(-1);
            if (onSelectMulti)
                onSelectMulti(selSet);
        }
        pos = t;
        if (onSeek)
            onSeek(t);
        update();
    }

    void mouseMoveEvent(QMouseEvent *e) override {
        if (!tl)
            return;
        QPointF pt = e->position();
        double t = qBound(0.0, (pt.x() - headW) / pps, qMax(0.0, tl->duration));

        if (drag_ != DragNone && dragIdx_ >= 0 && (e->buttons() & Qt::LeftButton)) {
            double minD = 1.0 / qMax(1.0, tl->fps);  // 最短一帧
            if (drag_ == DragMove) {
                double d = t - dragPressT_;
                double ns = dragOrigS_ + d, ne = dragOrigE_ + d;
                if (ns < 0) {
                    ne -= ns;
                    ns = 0;
                }
                tmpS = ns;
                tmpE = ne;
            } else if (drag_ == DragTrimL) {
                tmpS = qBound(0.0, t, dragOrigE_ - minD);
            } else {
                tmpE = qMax(dragOrigS_ + minD, t);
            }
            update();
            return;
        }

        if (!(e->buttons() & Qt::LeftButton))
            return;
        pos = t;
        if (onSeek)
            onSeek(t);
        update();
    }

    void mouseReleaseEvent(QMouseEvent *) override {
        if (drag_ != DragNone && dragIdx_ >= 0) {
            if (qAbs(tmpS - dragOrigS_) > 1e-6 || qAbs(tmpE - dragOrigE_) > 1e-6) {
                if (onEdit)
                    onEdit(dragIdx_, dragOrigS_, dragOrigE_, tmpS, tmpE);
            }
            drag_ = DragNone;
            tmpIdx = -1;
            dragIdx_ = -1;
            unsetCursor();
            update();
        }
    }

    void keyPressEvent(QKeyEvent *e) override {
        if ((e->key() == Qt::Key_Delete || e->key() == Qt::Key_Backspace) && onDelete) {
            std::vector<int> victims(selSet.begin(), selSet.end());
            if (victims.empty() && sel >= 0)
                victims.push_back(sel);
            if (victims.empty()) {
                QWidget::keyPressEvent(e);
                return;
            }
            // 多选时不做波纹（逐个波纹会互相挤走），只有单选才接 Shift
            const bool ripple = victims.size() == 1 && (e->modifiers() & Qt::ShiftModifier);
            std::sort(victims.begin(), victims.end(), std::greater<int>());
            for (int i : victims)
                onDelete(i, ripple);
            selSet.clear();
            sel = -1;
            e->accept();
            update();
            return;
        }
        if (e->key() == Qt::Key_Escape) {
            selSet.clear();
            sel = -1;
            update();
            e->accept();
            return;
        }
        QWidget::keyPressEvent(e);
    }

    // ── 从这里接收从「效果插件」表拖来的效果（PR 里是把效果拖到时间轴）──
    void dragEnterEvent(QDragEnterEvent *e) override {
        if (e->mimeData()->hasFormat(QStringLiteral("application/x-apoe-fx")) ||
            e->mimeData()->hasFormat(QStringLiteral("application/x-apoe-fxlib")))
            e->acceptProposedAction();
        else
            e->ignore();
    }

    void dragMoveEvent(QDragMoveEvent *e) override {
        if (e->mimeData()->hasFormat(QStringLiteral("application/x-apoe-fx")) ||
            e->mimeData()->hasFormat(QStringLiteral("application/x-apoe-fxlib")))
            e->acceptProposedAction();
        else
            e->ignore();
    }

    void dropEvent(QDropEvent *e) override {
        const QString fmt = QStringLiteral("application/x-apoe-fx");
        const QString libFmt = QStringLiteral("application/x-apoe-fxlib");
        const bool isFx = e->mimeData()->hasFormat(fmt);
        const bool isLib = e->mimeData()->hasFormat(libFmt);
        if (!tl || (!isFx && !isLib) || (isFx && !onDropFx) || (isLib && !onDropLib)) {
            e->ignore();
            return;
        }
        const QPointF pos = e->position();
        const double t = (pos.x() - headW) / pps;
        const int V = vTracks();
        const int row = (int)std::floor((pos.y() - rulerH) / trackH);
        int hit = -1;
        if (row >= 0 && row < V) {
            const int track = V - 1 - row;
            for (int i = 0; i < (int)tl->clips.size(); ++i) {
                const auto &c = tl->clips[i];
                if (c.deleted || c.track != track)
                    continue;
                if (t >= c.start - 0.0005 && t <= c.end + 0.0005) {
                    hit = i;
                    break;
                }
            }
        }
        if (isLib) {
            // 左「效果面板」拖下来的内置效果
            const QString kind = QString::fromUtf8(e->mimeData()->data(libFmt));
            if (hit < 0) {
                std::vector<int> v(selSet.begin(), selSet.end());
                if (v.empty() && sel >= 0)
                    v.push_back(sel);
                for (int i : v)
                    onDropLib(i, kind.toStdString());
                if (!v.empty()) {
                    e->acceptProposedAction();
                    update();
                } else {
                    e->ignore();
                }
                return;
            }
            sel = hit;
            selSet = {hit};
            onDropLib(hit, kind.toStdString());
            e->acceptProposedAction();
            update();
            return;
        }
        if (hit < 0) {
            // 落在轨道空白处：用当前选中的片段（多选也行）
            std::vector<int> v(selSet.begin(), selSet.end());
            if (v.empty() && sel >= 0)
                v.push_back(sel);
            const QByteArray payload = e->mimeData()->data(fmt);
            for (int i : v)
                onDropFx(i, std::string(payload.constData(), (size_t)payload.size()));
            if (!v.empty()) {
                e->acceptProposedAction();
                update();
            } else {
                e->ignore();
            }
            return;
        }
        sel = hit;
        const QByteArray payload = e->mimeData()->data(fmt);
        onDropFx(hit, std::string(payload.constData(), (size_t)payload.size()));
        e->acceptProposedAction();
        update();
    }

    void wheelEvent(QWheelEvent *e) override {
        if (e->modifiers() & Qt::ControlModifier) {
            double f = e->angleDelta().y() > 0 ? 1.15 : 1 / 1.15;
            pps = qBound(1.0, pps * f, 4000.0);
            refreshSize();
            e->accept();
        } else {
            e->ignore();
        }
    }
};

// ───────────────────────── 主窗口 ─────────────────────────
class PrEditor : public QMainWindow {
public:
    PrEditor() {
        setWindowTitle(QStringLiteral("APOE 剪辑编辑器"));
        if (QScreen *scr = QGuiApplication::primaryScreen()) {
            QSize a = scr->availableGeometry().size();
            // 高度别再压 1000：4K/平板竖屏还原后都够用，横向仍留 1600 的习惯上限
            resize(qMin(1600, (int)(a.width() * 0.92)), (int)(a.height() * 0.95));
        } else {
            resize(1500, 900);
        }
        setStyleSheet(QString("QMainWindow{background:%1}"
                              "QWidget{color:%2;font-size:12px}"
                              "QMenuBar{background:%3}QMenuBar::item:selected{background:%4}"
                              "QMenu{background:%3;border:1px solid #3a3a3a}"
                              "QMenu::item:selected{background:%4}"
                              "QDockWidget::title{background:%3;padding:4px}"
                              "QTreeWidget,QListWidget{background:%5;border:1px solid #333}"
                              "QHeaderView::section{background:%3;border:0;padding:3px}"
                              "QStatusBar{background:%3}")
                          .arg(kBg, kText, kHeader, kAccent, kPanel));
        buildUi();
        buildMenus();
        startWorker();
    }

    ~PrEditor() override { stopWorker(); }

    void loadProject(const QString &path, const QString &mediaRoot, const QString &proxyDir) {
        path_ = path;
        media_root_ = mediaRoot;
        proxy_dir_ = proxyDir;
        reload();
    }

private:
    // ── UI ──
    ProgramMonitor *mon_ = nullptr;
    TimelineView *tlv_ = nullptr;
    QTreeWidget *fxTree_ = nullptr;
    QListWidget *fxList_ = nullptr;
    bool autoKey_ = false;      // 自动记录器：改参数就落关键帧
    bool filling_ = false;      // 刷新效果控件时屏蔽 itemChanged
    QToolButton *autoKeyBtn_ = nullptr;
    QString curParamKey_;   // 效果控件里当前选中的参数（◀ ◆ ▶ 的作用对象）
    QLabel *tcLabel_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    QSlider *scrub_ = nullptr;
    QPushButton *playBtn_ = nullptr;
    QAction *playAct_ = nullptr;
    QActionGroup *qualityGroup_ = nullptr;

    // ── 工程 ──
    pr::Timeline tl_;
    QString path_, media_root_, proxy_dir_;
    bool hasProj_ = false;
    double pos_ = 0.0;
    int sel_ = -1;
    std::set<int> selMulti_;  // 时间轴上的多选（效果控件里的"拖到这里"会作用到全部）
    bool playing_ = false;
    int previewW_ = 1280, previewH_ = 720;

    // ── 编辑（撤销栈）──
    struct TimeVal {
        double s = 0, e = 0, in = 0;
    };
    struct Cmd {
        int idx = -1;
        int kind = 0;  // 0 = 改时间, 1 = 删除/恢复
        TimeVal before, after;
        bool del_before = false, del_after = false;
    };
    std::vector<Cmd> undo_, redo_;
    QAction *undoAct_ = nullptr, *redoAct_ = nullptr;
    QDockWidget *ecDock_ = nullptr;
    bool dirty_ = false;

    // ── 渲染线程 ──
    std::thread worker_;
    std::mutex wm_;
    std::condition_variable wcv_;
    bool wQuit_ = false, wHas_ = false;
    double wT_ = 0;
    QTimer *clock_ = nullptr;
    QElapsedTimer tickT_;

    void buildUi() {
        // 中央：节目面板 + 上方时间码条 + 下方拖动条
        auto *central = new QWidget;
        auto *v = new QVBoxLayout(central);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(0);

        auto *bar = new QWidget;
        bar->setStyleSheet(QString("background:%1").arg(kHeader));
        auto *h = new QHBoxLayout(bar);
        h->setContentsMargins(8, 4, 8, 4);
        tcLabel_ = new QLabel(timecode(0, 30));
        QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont);
        mono.setPointSizeF(mono.pointSizeF() + 3);
        tcLabel_->setFont(mono);
        tcLabel_->setStyleSheet("color:#9fd0ff");
        playBtn_ = new QPushButton(QStringLiteral("▶ 播放"));
        playBtn_->setFixedWidth(88);
        connect(playBtn_, &QPushButton::clicked, this, [this] { togglePlay(); });
        statusLabel_ = new QLabel(QStringLiteral("未载入工程"));
        statusLabel_->setStyleSheet("color:#8a8a8a");
        h->addWidget(tcLabel_);
        h->addSpacing(12);
        h->addWidget(playBtn_);
        h->addStretch(1);
        h->addWidget(statusLabel_);
        v->addWidget(bar);

        mon_ = new ProgramMonitor;
        mon_->setMinimumSize(320, 180);
        v->addWidget(mon_, 1);

        scrub_ = new QSlider(Qt::Horizontal);
        scrub_->setRange(0, 1000);
        connect(scrub_, &QSlider::sliderMoved, this, [this](int v) {
            if (!hasProj_)
                return;
            seek(tl_.duration * v / 1000.0);
        });
        v->addWidget(scrub_);
        setCentralWidget(central);

        // 左：效果面板
        auto *fxDock = new QDockWidget(QStringLiteral("效果面板"), this);
        fxList_ = new FxLibList;
        struct FxItem {
            const char *name;
            bool supported;
            const char *key;   // 能拖时的 payload；nullptr = 拖不出去
        };
        const FxItem items[] = {
            {"运动（位置/缩放/旋转/锚点）", true, "motion"},
            {"不透明度", true, "opacity"},
            {"时间重映射（变速/定帧）", true, "timewarp"},
            {"裁剪", false, nullptr},
            {"变换", false, nullptr},
            {"基本 3D", false, nullptr},
            {"亮度与对比度", false, nullptr},
            {"Lumetri 颜色", false, nullptr},
            {"音频增益", false, nullptr},
            {"文字（PR 字幕）", false, nullptr},
        };
        for (const auto &it : items) {
            auto *li = new QListWidgetItem(QString::fromUtf8(it.name));
            if (!it.supported) {
                li->setForeground(QColor("#6b6b6b"));
                li->setToolTip(QStringLiteral("该效果当前版本尚未实现"));
            } else {
                li->setForeground(QColor(kText));
                li->setToolTip(QStringLiteral("拖到「效果控件」或时间轴的片段上"));
                if (it.key)
                    li->setData(Qt::UserRole, QString::fromUtf8(it.key));
            }
            fxList_->addItem(li);
        }
        fxDock->setWidget(fxList_);
        addDockWidget(Qt::LeftDockWidgetArea, fxDock);

        // 右：效果控件
        auto *ecDock = new QDockWidget(QStringLiteral("效果控件"), this);
        ecDock_ = ecDock;
        fxTree_ = new QTreeWidget;
        fxTree_->setColumnCount(3);
        fxTree_->setHeaderLabels({QStringLiteral("参数"), QStringLiteral("当前值"), QStringLiteral("关键帧")});
        fxTree_->setRootIsDecorated(true);
        fxTree_->setAlternatingRowColors(false);
        fxTree_->header()->setStretchLastSection(false);
        fxTree_->header()->setSectionResizeMode(QHeaderView::Interactive);
        fxTree_->setColumnWidth(0, 160);
        fxTree_->setColumnWidth(1, 116);
        fxTree_->setColumnWidth(2, 62);
        fxTree_->setTextElideMode(Qt::ElideRight);
        fxTree_->header()->setStretchLastSection(false);
        fxTree_->setAcceptDrops(true);
        fxTree_->viewport()->setAcceptDrops(true);
        fxTree_->installEventFilter(this);
        fxTree_->viewport()->installEventFilter(this);
        fxTree_->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(fxTree_, &QTreeWidget::customContextMenuRequested, this,
                [this](const QPoint &p) { fxContextMenu(p); });
        connect(fxTree_, &QTreeWidget::currentItemChanged, this,
                [this](QTreeWidgetItem *cur, QTreeWidgetItem *) {
                    curParamKey_ = cur ? cur->data(0, Qt::UserRole + 1).toString() : QString();
                    blog(LOG_INFO, "[apoe] 选中参数行: %s", curParamKey_.toUtf8().constData());
                });
        connect(fxTree_, &QTreeWidget::itemClicked, this,
                [this](QTreeWidgetItem *it, int) {
                    if (!it) return;
                    curParamKey_ = it->data(0, Qt::UserRole + 1).toString();
                    blog(LOG_INFO, "[apoe] itemClicked key=%s", curParamKey_.toUtf8().constData());
                });
        connect(fxTree_, &QTreeWidget::itemChanged, this,
                [this](QTreeWidgetItem *it, int col) {
                    if (col == 1)
                        onParamEdited(it);
                });
        // 上面一条工具行：自动记录器（PR 那个红点）
        auto *ecHost = new QWidget;
        auto *ecV = new QVBoxLayout(ecHost);
        ecV->setContentsMargins(0, 0, 0, 0);
        ecV->setSpacing(0);
        auto *ecBar = new QWidget;
        auto *ecH = new QHBoxLayout(ecBar);
        ecH->setContentsMargins(6, 3, 6, 3);
        ecH->setSpacing(6);
        autoKeyBtn_ = new QToolButton;
        autoKeyBtn_->setText(QStringLiteral("● 自动记录"));
        autoKeyBtn_->setCheckable(true);
        autoKeyBtn_->setToolTip(QStringLiteral("打开后：改参数值就自动在当前时间打关键帧"));
        autoKeyBtn_->setStyleSheet(
            "QToolButton{color:#8a8a8a;background:transparent;border:1px solid #3a3a3a;"
            "border-radius:3px;padding:2px 6px}"
            "QToolButton:checked{color:#ff5f56;border-color:#7a3a36;background:#2c2326}");
        connect(autoKeyBtn_, &QToolButton::toggled, this, [this](bool on) {
            autoKey_ = on;
            statusBar()->showMessage(on ? QStringLiteral("自动记录器：开 —— 改参数就落关键帧")
                                        : QStringLiteral("自动记录器：关"),
                                     4000);
        });
        ecH->addWidget(autoKeyBtn_);
        auto mkKeyBtn = [&](const QString &txt, const QString &tip) {
            auto *b = new QToolButton;
            b->setText(txt);
            b->setToolTip(tip);
            b->setAutoRaise(true);
            b->setFixedSize(24, 22);
            b->setStyleSheet(
                "QToolButton{color:#d0d0d0;border:1px solid #3a3a3a;border-radius:3px;"
                "background:#262626}"
                "QToolButton:hover{background:#3a3a3a}");
            ecH->addWidget(b);
            return b;
        };
        auto *btnPrev = mkKeyBtn(QStringLiteral("◀"), QStringLiteral("上一个关键帧"));
        auto *btnKey = mkKeyBtn(QStringLiteral("◆"), QStringLiteral("在当前时间添加 / 删除关键帧"));
        auto *btnNext = mkKeyBtn(QStringLiteral("▶"), QStringLiteral("下一个关键帧"));
        // 键盘通道（平板的手指点按钮若被输入法层拦截，可用这三组快捷键）
        new QShortcut(QKeySequence("Ctrl+Alt+K"), this, [this] { keyStepByUi(0); });
        new QShortcut(QKeySequence("Ctrl+Alt+Comma"), this, [this] { keyStepByUi(-1); });
        new QShortcut(QKeySequence("Ctrl+Alt+Period"), this, [this] { keyStepByUi(+1); });
        connect(btnPrev, &QToolButton::clicked, this, [this] { keyStepByUi(-1); });
        connect(btnKey, &QToolButton::clicked, this, [this] { keyStepByUi(0); });
        connect(btnNext, &QToolButton::clicked, this, [this] { keyStepByUi(+1); });
        auto *ecTip = new QLabel(QStringLiteral("选中参数行后生效"));
        ecTip->setStyleSheet("color:#6f6f6f");
        ecH->addWidget(ecTip, 1);
        ecV->addWidget(ecBar);
        ecV->addWidget(fxTree_, 1);
        ecDock->setWidget(ecHost);
        ecDock->setMinimumWidth(340);
        addDockWidget(Qt::RightDockWidgetArea, ecDock);

        // 下：时间轴
        auto *tlDock = new QDockWidget(QStringLiteral("时间轴"), this);
        auto *scroll = new QScrollArea;
        scroll->setWidgetResizable(false);
        // 别让内容的 sizeHint 变成滚动区自己的 sizeHint：时间轴是"有多高就画多少"，
        // 47 条轨道的内容高 1438 会把整个窗口的最小高度顶到 1438（屏幕才 1215）。
        scroll->setSizeAdjustPolicy(QAbstractScrollArea::AdjustIgnored);
        tlv_ = new TimelineView;
        tlv_->onSeek = [this](double t) { seek(t, true); };
        tlv_->onSelect = [this](int idx) {
            sel_ = idx;
            fillEffectControls();
        };
        tlv_->onSelectMulti = [this](const std::set<int> &s) {
            selMulti_ = s;
            fillEffectControls();
        };
        tlv_->onDropLib = [this](int idx, const std::string &kind) { applyBuiltinFx(idx, kind); };
        tlv_->onDropFx = [this](int idx, const std::string &payload) {
            addFxPayload(idx, payload);
        };
        tlv_->onEdit = [this](int idx, double oS, double oE, double nS, double nE) {
            commitTimeEdit(idx, oS, oE, nS, nE);
        };
        tlv_->onDelete = [this](int idx, bool ripple) { deleteClip(idx, ripple); };
        tlv_->setFocusPolicy(Qt::StrongFocus);
        scroll->setWidget(tlv_);
        scroll->setStyleSheet("QScrollArea{background:#1e1e1e;border:0}");
        tlDock->setWidget(scroll);
        addDockWidget(Qt::BottomDockWidgetArea, tlDock);
        tlDock->setMinimumHeight(240);

        // 右下方：ONNX 推理（GPU 后端：CUDA / TensorRT / DirectML）
        auto *onnxDock = new QDockWidget(QStringLiteral("ONNX 推理"), this);
        auto grab = [this](QImage &out) -> bool {
            if (!hasProj_)
                return false;
            std::vector<uint8_t> buf;
            std::string err;
            pr::ComposeOpts co;
            co.canvas_w = 0;
            co.canvas_h = 0;
            co.proxy_dir = proxy_dir_.toStdString();
            if (!pr::compose_frame(tl_, pos_, co, buf, err))
                return false;
            QImage img((const uchar *)buf.data(), tl_.width, tl_.height, tl_.width * 4,
                       QImage::Format_RGBA8888);
            // 推理不需要原分辨率，4K 直接丢给模型只会白烧一遍显存
            if (img.width() > 1280)
                img = img.scaledToWidth(1280, Qt::FastTransformation);
            out = img.copy();
            return !out.isNull();
        };
        onnxDock->setWidget(apoe::editor::make_onnx_panel(onnxDock, grab));
        addDockWidget(Qt::RightDockWidgetArea, onnxDock);
        onnxDock->setMinimumWidth(320);
        // 效果插件（读指定目录下的可执行文件）
        auto *fxpDock = new QDockWidget(QStringLiteral("效果插件"), this);
        fxpDock->setWidget(apoe::editor::make_fx_panel(fxpDock, grab));
        addDockWidget(Qt::RightDockWidgetArea, fxpDock);
        fxpDock->setMinimumWidth(320);
        if (ecDock_) {
            // 「效果控件」要常驻可见（拖效果进来就是看这里），别再跟 ONNX/效果插件
            // 挤成一排 tab —— 那样默认只露「效果插件」，用户拖过去根本找不到落点。
            splitDockWidget(ecDock_, onnxDock, Qt::Vertical);
            tabifyDockWidget(onnxDock, fxpDock);
            ecDock_->raise();
        }
    }

    void buildMenus() {
        QMenu *proj = menuBar()->addMenu(QStringLiteral("工程"));
        proj->addAction(QStringLiteral("打开工程…"), this, [this] { openDialog(); });
        proj->addAction(QStringLiteral("重新载入"), this, [this] { reload(); });
        proj->addSeparator();
        QAction *saveHere = proj->addAction(QStringLiteral("保存工程"), this,
                                            [this] { saveAs(true, true); });
        saveHere->setShortcut(QKeySequence::Save);
        QAction *saveA = proj->addAction(QStringLiteral("另存工程为…"), this, [this] { saveAs(); });
        saveA->setShortcut(QKeySequence::SaveAs);
        proj->addAction(QStringLiteral("另存副本（不弹窗）"), this, [this] { saveAs(true); });
        proj->addSeparator();
        proj->addAction(QStringLiteral("退出"), this, [this] { close(); });

        QMenu *edit = menuBar()->addMenu(QStringLiteral("编辑"));
        undoAct_ = edit->addAction(QStringLiteral("撤销"), this, [this] { doUndo(); });
        undoAct_->setShortcut(QKeySequence::Undo);
        redoAct_ = edit->addAction(QStringLiteral("重做"), this, [this] { doRedo(); });
        redoAct_->setShortcut(QKeySequence::Redo);
        undoAct_->setEnabled(false);
        redoAct_->setEnabled(false);
        edit->addSeparator();
        for (const char *n : {"剪切", "复制", "粘贴", "全选"}) {
            QAction *a = edit->addAction(QString::fromUtf8(n));
            a->setEnabled(false);
        }

        QMenu *layer = menuBar()->addMenu(QStringLiteral("图层"));
        layer->addAction(QStringLiteral("新建图层"), this, [this] {
            QMessageBox::information(this, QStringLiteral("图层"),
                                     QStringLiteral("图层增删要在 Premiere 里改工程文件；\n"
                                                    "APOE 是只读播放器 + 效果查看，不落盘改造工程。"));
        });
        layer->addAction(QStringLiteral("删除图层"))->setEnabled(false);

        QMenu *clip = menuBar()->addMenu(QStringLiteral("剪辑"));
        clip->addAction(QStringLiteral("定位到所选片段"), this, [this] {
            if (sel_ >= 0 && sel_ < (int)tl_.clips.size())
                seek(tl_.clips[sel_].start);
        });
        clip->addAction(QStringLiteral("选中上一个片段"), this, [this] { stepClip(-1); });
        clip->addAction(QStringLiteral("选中下一个片段"), this, [this] { stepClip(1); });
        clip->addSeparator();
        QAction *delA = clip->addAction(QStringLiteral("删除片段"), this,
                                       [this] { deleteSelectedClips(false); });
        delA->setShortcut(QKeySequence::Delete);
        QAction *ripA = clip->addAction(QStringLiteral("波纹删除片段"), this,
                                        [this] { deleteSelectedClips(true); });
        ripA->setShortcut(QKeySequence(Qt::SHIFT | Qt::Key_Delete));
        clip->addSeparator();
        clip->addAction(QStringLiteral("全选片段"), this, [this] { selectAllClips(); });
        QAction *lnkA = clip->addAction(QStringLiteral("链接 / 取消链接音频"), this, [this] {
            if (!tlv_)
                return;
            tlv_->audioLinked = !tlv_->audioLinked;
            tlv_->update();
            statusBar()->showMessage(tlv_->audioLinked
                                         ? QStringLiteral("音视频已链接：点视频会顺带选中对齐的音频")
                                         : QStringLiteral("音视频已解绑：音频可以单独点选（Ctrl 多选）"));
        });
        lnkA->setCheckable(true);
        lnkA->setChecked(true);
        QObject::connect(lnkA, &QAction::toggled, this, [this](bool on) {
            if (tlv_) {
                tlv_->audioLinked = on;
                tlv_->update();
            }
        });

        QMenu *seq = menuBar()->addMenu(QStringLiteral("序列项目"));
        auto *q = seq->addMenu(QStringLiteral("预览质量（节目面板）"));
        qualityGroup_ = new QActionGroup(this);
        auto addQ = [&](const char *name, int w, int h) {
            QAction *a = q->addAction(QString::fromUtf8(name));
            a->setCheckable(true);
            qualityGroup_->addAction(a);
            if (w == previewW_)
                a->setChecked(true);
            connect(a, &QAction::triggered, this, [this, w, h] {
                previewW_ = w;
                previewH_ = h;
                requestFrame(true);
            });
        };
        addQ("1/4（快）", 640, 360);
        addQ("1/2", 1280, 720);
        addQ("全分辨率", 0, 0);
        seq->addSeparator();
        QAction *px = seq->addAction(QStringLiteral("代理目录：未设置"));
        px->setEnabled(false);
        seq->addAction(QStringLiteral("序列信息…"), this, [this] { showInfo(); });

        QMenu *tools = menuBar()->addMenu(QStringLiteral("工具"));
        tools->addAction(QStringLiteral("渲染当前帧到 PNG…"), this, [this] { dumpFrame(); });
        tools->addAction(QStringLiteral("刷新画面"), this, [this] { requestFrame(true); });

        QMenu *win = menuBar()->addMenu(QStringLiteral("窗口"));
        const auto docks = findChildren<QDockWidget *>();
        for (QDockWidget *d : docks)
            win->addAction(d->toggleViewAction());

        statusBar()->showMessage(QStringLiteral("就绪"));
    }

    // ── 载入 ──
    void openDialog() {
        QString f = QFileDialog::getOpenFileName(this, QStringLiteral("打开 Premiere 工程"), QString(),
                                                QStringLiteral("Premiere 工程 (*.prproj);;所有文件 (*)"));
        if (f.isEmpty())
            return;
        if (media_root_.isEmpty())
            media_root_ = QFileInfo(f).absolutePath();
        if (proxy_dir_.isEmpty())
            proxy_dir_ = QFileInfo(f).absolutePath() + "/proxy";
        loadProject(f, media_root_, proxy_dir_);
    }

    void reload() {
        if (path_.isEmpty()) {
            mon_->setStatus(QStringLiteral("没有工程：工程 → 打开工程…"));
            return;
        }
        pr::Timeline tl;
        pr::Options po;
        po.media_root = media_root_.toStdString();
        po.proxy_dir = proxy_dir_.toStdString();
        std::string err;
        bool ok = pr::parse_project(path_.toStdString(), po, tl, err);
        if (!ok) {
            hasProj_ = false;
            mon_->setStatus(QStringLiteral("载入失败：%1").arg(QString::fromStdString(err)));
            statusLabel_->setText(QStringLiteral("载入失败"));
            return;
        }
        // 侧车：片段上挂的效果插件（工程文件里没有这个概念）
        {
            std::string fxerr;
            editor::load_clip_fx(path_.toStdString(), tl, fxerr);
        }
        {
            std::lock_guard<std::mutex> lk(wm_);
            tl_ = tl;
        }
        hasProj_ = true;
        sel_ = -1;
        selMulti_.clear();
        pos_ = 0;
        // 换了工程，之前的编辑历史就没意义了，否则撤销会撤到另一个工程上
        undo_.clear();
        redo_.clear();
        dirty_ = false;
        if (undoAct_)
            undoAct_->setEnabled(false);
        if (redoAct_)
            redoAct_->setEnabled(false);
        setWindowTitle(QString("APOE 剪辑编辑器 — %1").arg(QFileInfo(path_).fileName()));
        tlv_->tl = &tl_;
        tlv_->pps = qBound(4.0, (width() - 160.0) / qMax(1.0, tl_.duration), 400.0);
        tlv_->refreshSize();
        tlv_->pos = 0;
        tlv_->sel = -1;
        tlv_->update();
        scrub_->setValue(0);
        tcLabel_->setText(timecode(0, tl_.fps));
        QString proxyTxt = proxy_dir_.isEmpty() ? QStringLiteral("代理目录：未设置")
                                                : QStringLiteral("代理目录：%1").arg(proxy_dir_);
        statusLabel_->setText(QString("%1 段视频 / %2 段音频 · %3×%4@%5 · %6")
                                  .arg(tl_.clips.size())
                                  .arg(tl_.audio_clips.size())
                                  .arg(tl_.width)
                                  .arg(tl_.height)
                                  .arg(tl_.fps, 0, 'f', 2)
                                  .arg(proxyTxt));
        statusBar()->showMessage(QString("已载入 %1").arg(path_));
        fillEffectControls();
        requestFrame(true);
    }

    void showInfo() {
        if (!hasProj_) {
            QMessageBox::information(this, QStringLiteral("序列信息"), QStringLiteral("尚未载入工程"));
            return;
        }
        QStringList lines;
        lines << QString("工程：%1").arg(path_);
        lines << QString("画布：%1×%2 @ %3 fps").arg(tl_.width).arg(tl_.height).arg(tl_.fps, 0, 'f', 3);
        lines << QString("时长：%1 秒").arg(tl_.duration, 0, 'f', 3);
        lines << QString("视频片段：%1，音频片段：%2").arg(tl_.clips.size()).arg(tl_.audio_clips.size());
        int kf = 0;
        for (const auto &c : tl_.clips)
            kf += c.keyframe_count();
        lines << QString("关键帧总数：%1").arg(kf);
        lines << QString("文字层（未渲染）：%1").arg(tl_.text_count());
        for (const auto &w : tl_.warnings)
            lines << QString("⚠ %1").arg(QString::fromStdString(w));
        QMessageBox::information(this, QStringLiteral("序列信息"), lines.join("\n"));
    }

    // ── 编辑核心 ──
    TimeVal valOf(int i) const {
        TimeVal v;
        if (i >= 0 && i < (int)tl_.clips.size()) {
            v.s = tl_.clips[i].start;
            v.e = tl_.clips[i].end;
            v.in = tl_.clips[i].in_point;
        }
        return v;
    }

    void applyVal(int i, const TimeVal &v) {
        if (i < 0 || i >= (int)tl_.clips.size())
            return;
        auto &c = tl_.clips[i];
        double minD = 1.0 / qMax(1.0, tl_.fps);
        c.start = qMax(0.0, v.s);
        c.end = qMax(c.start + minD, v.e);
        c.in_point = qMax(0.0, v.in);
        dirty_ = true;
    }

    void refreshEditUi() {
        if (undoAct_)
            undoAct_->setEnabled(!undo_.empty());
        if (redoAct_)
            redoAct_->setEnabled(!redo_.empty());
        tlv_->refreshSize();
        tlv_->update();
        fillEffectControls();
        if (dirty_)
            setWindowTitle(QStringLiteral("APOE 剪辑编辑器 — ") + QFileInfo(path_).fileName() +
                           QStringLiteral(" *"));
    }

    // 时间轴拖动/裁切回传
    void commitTimeEdit(int idx, double oS, double oE, double nS, double nE) {
        if (idx < 0 || idx >= (int)tl_.clips.size())
            return;
        Cmd c;
        c.idx = idx;
        c.kind = 0;
        c.before = valOf(idx);
        c.after = c.before;
        c.after.s = nS;
        c.after.e = nE;
        // 只有"裁头"才推源入点；整体平移（时长没变）绝不能动 in_point，
        // 否则片段挪了位置、画面内容也跟着跳，看起来就是"图还在原地"。
        double delta = nS - oS;
        bool sameLen = qAbs((oE - oS) - (nE - nS)) < 1e-6;
        if (!sameLen && delta > 1e-6)
            c.after.in = qMax(0.0, c.before.in + delta);
        applyVal(idx, c.after);
        undo_.push_back(c);
        redo_.clear();
        statusBar()->showMessage(
            QStringLiteral("片段 %1：%2→%3s 改为 %4→%5s").arg(idx).arg(oS, 0, 'f', 2).arg(oE, 0, 'f', 2).arg(nS, 0, 'f', 2).arg(nE, 0, 'f', 2),
            4000);
        refreshEditUi();
        requestFrame(true);
    }

    std::vector<int> selectedClips() const {
        std::vector<int> v(selMulti_.begin(), selMulti_.end());
        if (sel_ >= 0 && std::find(v.begin(), v.end(), sel_) == v.end())
            v.push_back(sel_);
        return v;
    }

    void selectAllClips() {
        std::set<int> all;
        for (int i = 0; i < (int)tl_.clips.size(); ++i)
            if (!tl_.clips[i].deleted)
                all.insert(i);
        selMulti_ = all;
        if (tlv_) {
            tlv_->selSet = all;
            tlv_->sel = -1;
            tlv_->update();
        }
        fillEffectControls();
        statusBar()->showMessage(QStringLiteral("已全选 %1 个片段").arg((int)all.size()));
    }

    void deleteSelectedClips(bool ripple) {
        std::vector<int> v = selectedClips();
        if (v.empty())
            return;
        const bool rp = ripple && v.size() == 1;
        std::sort(v.begin(), v.end(), std::greater<int>());
        for (int i : v)
            deleteClip(i, rp);
        selMulti_.clear();
        sel_ = -1;
        if (tlv_) {
            tlv_->selSet.clear();
            tlv_->sel = -1;
            tlv_->update();
        }
        fillEffectControls();
        requestFrame(true);
    }

    void deleteClip(int idx, bool ripple) {
        if (idx < 0 || idx >= (int)tl_.clips.size())
            return;
        auto &c = tl_.clips[idx];
        if (c.deleted)
            return;
        Cmd cmd;
        cmd.idx = idx;
        cmd.kind = 1;
        cmd.del_before = false;
        cmd.del_after = true;
        c.deleted = true;
        undo_.push_back(cmd);
        redo_.clear();
        dirty_ = true;

        if (ripple) {
            // 波纹删除：同轨道、原本在这段之后的片段整体前移它的时长
            double gap = c.end - c.start;
            int moved = 0;
            for (int i = 0; i < (int)tl_.clips.size(); ++i) {
                auto &o = tl_.clips[i];
                if (i == idx || o.deleted || o.track != c.track || o.start < c.end - 1e-9)
                    continue;
                Cmd m;
                m.idx = i;
                m.kind = 0;
                m.before = valOf(i);
                m.after = m.before;
                m.after.s = qMax(0.0, o.start - gap);
                m.after.e = qMax(m.after.s + 1.0 / qMax(1.0, tl_.fps), o.end - gap);
                applyVal(i, m.after);
                undo_.push_back(m);
                ++moved;
            }
            statusBar()->showMessage(QStringLiteral("波纹删除：%1 个后续片段前移 %2s")
                                         .arg(moved)
                                         .arg(gap, 0, 'f', 2),
                                     4000);
        } else {
            statusBar()->showMessage(QStringLiteral("已删除片段 %1（Ctrl+Z 可撤销）").arg(idx), 4000);
        }
        refreshEditUi();
    }

    void doUndo() {
        if (undo_.empty())
            return;
        Cmd c = undo_.back();
        undo_.pop_back();
        if (c.kind == 0) {
            applyVal(c.idx, c.before);
        } else if (c.idx >= 0 && c.idx < (int)tl_.clips.size()) {
            tl_.clips[c.idx].deleted = c.del_before;
        }
        redo_.push_back(c);
        refreshEditUi();
        requestFrame(true);
    }

    void doRedo() {
        if (redo_.empty())
            return;
        Cmd c = redo_.back();
        redo_.pop_back();
        if (c.kind == 0) {
            applyVal(c.idx, c.after);
        } else if (c.idx >= 0 && c.idx < (int)tl_.clips.size()) {
            tl_.clips[c.idx].deleted = c.del_after;
        }
        undo_.push_back(c);
        refreshEditUi();
        requestFrame(true);
    }

    // 另存工程：保真补丁写回
    // overwrite=true：直接写回当前工程（Ctrl+S）；否则另存副本
    void saveAs(bool quick = false, bool overwrite = false) {
        if (!hasProj_) {
            QMessageBox::information(this, QStringLiteral("另存"), QStringLiteral("还没载入工程"));
            return;
        }
        QString def = QFileInfo(path_).dir().filePath(QFileInfo(path_).completeBaseName() +
                                                     QStringLiteral(" - APOE.prproj"));
        QString f = def;
        if (overwrite) {
            f = path_;                       // 覆盖当前工程，源那边靠 mtime 自己重载
        } else if (!quick) {
            f = QFileDialog::getSaveFileName(this, QStringLiteral("另存 Premiere 工程"), def,
                                             QStringLiteral("Premiere 工程 (*.prproj)"));
            if (f.isEmpty())
                return;
        }
        std::string plain, err;
        bool gz = false;
        if (!pr::load_project_text(path_.toStdString(), plain, gz, err)) {
            QMessageBox::warning(this, QStringLiteral("另存失败"), QString::fromStdString(err));
            return;
        }
        std::vector<pr::Patch> tps;
        std::vector<std::string> dels;
        int changed = 0, removed = 0;
        for (auto &c : tl_.clips) {
            if (c.deleted) {
                if (!c.obj_id.empty()) {
                    dels.push_back(c.obj_id);
                    ++removed;
                }
                continue;
            }
            size_t before = tps.size();
            pr::clip_time_patches(c, c.start, c.end, c.in_point, tps);
            if (tps.size() != before)
                ++changed;
        }
        std::string werr;
        bool ok = pr::save_project_staged(f.toStdString(), plain, gz, tps, dels, werr);
        if (!ok) {
            QMessageBox::warning(this, QStringLiteral("另存失败"),
                                 QString::fromStdString(werr) + "\n目标: " + f);
            return;
        }
        dirty_ = false;
        // 效果插件不是 prproj 的一部分，跟着工程写一份侧车（<工程>.apoe-fx.ini）
        {
            std::string fxerr;
            std::lock_guard<std::mutex> lk(wm_);
            editor::save_clip_fx(f.toStdString(), tl_, fxerr);
            if (!fxerr.empty())
                werr += (werr.empty() ? "" : "；") + fxerr;
        }
        if (overwrite) {
            path_ = f;
            reload();      // 以刚写回的文件为准重建时间轴（清脏标记、清撤销栈）
        }
        setWindowTitle(QStringLiteral("APOE 剪辑编辑器 — ") + QFileInfo(f).fileName());
        QString msg = QStringLiteral("%1：\n%2\n\n改动片段 %3 个，删除 %4 个，写入补丁 %5 条。")
                          .arg(overwrite ? QStringLiteral("已保存") : QStringLiteral("已另存"))
                          .arg(f)
                          .arg(changed)
                          .arg(removed)
                          .arg(tps.size());
        if (!werr.empty())
            msg += QStringLiteral("\n\n注意：") + QString::fromStdString(werr);
        statusBar()->showMessage(msg.simplified(), 8000);
        if (!quick)
            QMessageBox::information(this, QStringLiteral("另存完成"), msg);
    }

    // ── 播放 ──
    void togglePlay() { setPlaying(!playing_); }

    void setPlaying(bool on) {
        playing_ = on;
        playBtn_->setText(on ? QStringLiteral("❚❚ 暂停") : QStringLiteral("▶ 播放"));
        if (on && !clock_) {
            clock_ = new QTimer(this);
            connect(clock_, &QTimer::timeout, this, [this] { onClock(); });
            tickT_.start();
            clock_->start(33);
        }
        if (!on && clock_) {
            clock_->stop();
            clock_->deleteLater();
            clock_ = nullptr;
        }
    }

    void onClock() {
        if (!playing_ || !hasProj_)
            return;
        double dt = tickT_.restart() / 1000.0;
        pos_ += qBound(0.0, dt, 0.2);
        if (pos_ > tl_.duration)
            pos_ = 0;
        tlv_->pos = pos_;
        tlv_->update();
        tcLabel_->setText(timecode(pos_, tl_.fps));
        scrub_->blockSignals(true);
        scrub_->setValue((int)(pos_ / qMax(0.001, tl_.duration) * 1000));
        scrub_->blockSignals(false);
        // 渲染跟不上就不追：每 ~0.4s 才投一次
        static double lastReq = 0;
        if (pos_ - lastReq > 0.4 || pos_ < lastReq) {
            lastReq = pos_;
            requestFrame(false);
        }
    }

    void seek(double t, bool doRender = true) {
        if (!hasProj_)
            return;
        pos_ = qBound(0.0, t, tl_.duration);
        tlv_->pos = pos_;
        tlv_->update();
        tcLabel_->setText(timecode(pos_, tl_.fps));
        scrub_->blockSignals(true);
        scrub_->setValue((int)(pos_ / qMax(0.001, tl_.duration) * 1000));
        scrub_->blockSignals(false);
        fillEffectControls();
        if (doRender)
            requestFrame(true);
    }

    void stepClip(int dir) {
        if (!hasProj_ || tl_.clips.empty())
            return;
        int best = -1;
        for (int i = 0; i < (int)tl_.clips.size(); ++i) {
            double st = tl_.clips[i].start;
            if (dir > 0 && st > pos_ + 0.01 && (best < 0 || st < tl_.clips[best].start))
                best = i;
            if (dir < 0 && st < pos_ - 0.01 && (best < 0 || st > tl_.clips[best].start))
                best = i;
        }
        if (best >= 0) {
            sel_ = best;
            tlv_->sel = best;
            seek(tl_.clips[best].start);
        }
    }

    // ── 效果控件 ──
    // ── 效果插件：拖放 / 移除 / 侧车 ──
    static bool parseFxPayload(const std::string &ini, pr::AppliedFx &a) {
        std::istringstream ss(ini);
        std::string line;
        while (std::getline(ss, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
                line.pop_back();
            size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            std::string k = line.substr(0, eq), v = line.substr(eq + 1);
            if (k == "path")
                a.plugin_path = v;
            else if (k == "name")
                a.plugin_name = v;
            else if (k.rfind("param.", 0) == 0)
                a.params.push_back({k.substr(6), v});
        }
        return !a.plugin_path.empty();
    }

    void saveSidecar() {
        if (path_.isEmpty())
            return;
        std::string err;
        std::lock_guard<std::mutex> lk(wm_);  // tl_ 被渲染线程读着，写侧车时别让它半改
        editor::save_clip_fx(path_.toStdString(), tl_, err);
    }

    void addFxPayload(int idx, const std::string &payload) {
        if (idx < 0 || idx >= (int)tl_.clips.size())
            return;
        pr::AppliedFx a;
        if (!parseFxPayload(payload, a))
            return;
        auto &c = tl_.clips[idx];
        for (auto &e : c.fx)
            if (e.plugin_path == a.plugin_path) {
                statusBar()->showMessage(QStringLiteral("这一段已经挂过 %1")
                                             .arg(QString::fromStdString(a.plugin_name)));
                fillEffectControls();
                return;
            }
        c.fx.push_back(a);
        dirty_ = true;
        saveSidecar();
        fillEffectControls();
        statusBar()->showMessage(QStringLiteral("已挂上 %1（%2 个参数）")
                                     .arg(QString::fromStdString(
                                         a.plugin_name.empty() ? a.plugin_path : a.plugin_name))
                                     .arg((int)a.params.size()));
    }

    // 左「效果面板」拖进来的内置效果：运动 / 不透明度 / 时间重映射。
    // 运动和不透明度是每段素材自带的组，拖进来只在效果控件里展开并定位；
    // 时间重映射不一样 —— 它默认没有，拖进来才真的建一条 100% 的映射曲线。
    void applyBuiltinFx(int idx, const std::string &kindIn) {
        if (idx < 0 || idx >= (int)tl_.clips.size())
            return;
        const QString kind = QString::fromStdString(kindIn);
        auto &c = tl_.clips[idx];
        QString what;
        bool created = false;
        if (kind == QStringLiteral("timewarp")) {
            what = QStringLiteral("时间重映射");
            if (c.time_map.empty()) {
                const double dur = qMax(0.001, c.end - c.start);
                pr::Key k0, k1;
                k0.t = 0.0;
                k0.v = c.in_point;
                k1.t = dur;
                k1.v = c.in_point + dur;
                c.time_map.keys = {k0, k1};
                dirty_ = true;
                created = true;
            }
        } else if (kind == QStringLiteral("motion")) {
            what = QStringLiteral("运动");
        } else if (kind == QStringLiteral("opacity")) {
            what = QStringLiteral("不透明度");
        } else {
            return;
        }
        sel_ = idx;
        selMulti_ = {idx};
        tlv_->sel = idx;
        tlv_->selSet = {idx};
        fillEffectControls();
        // 展开并定位到那一组
        QTreeWidgetItem *target = nullptr;
        for (int i = 0; i < fxTree_->topLevelItemCount() && !target; ++i) {
            QTreeWidgetItem *top = fxTree_->topLevelItem(i);
            if (!top)
                continue;
            if (top->text(0) == what) {
                target = top;
                break;
            }
            for (int j = 0; j < top->childCount(); ++j) {
                QTreeWidgetItem *ch = top->child(j);
                if (ch && ch->text(0) == what) {
                    target = ch;
                    break;
                }
            }
        }
        if (target) {
            target->setExpanded(true);
            fxTree_->setCurrentItem(target);
            fxTree_->scrollToItem(target);
        }
        tlv_->update();
        requestFrame(true);
        statusBar()->showMessage(
            created ? QStringLiteral("「%1」已启用（100% 线性映射）：片段 %2")
                          .arg(what)
                          .arg(idx)
                    : QStringLiteral("「%1」已在片段 %2 的效果控件里（内置组）").arg(what).arg(idx),
            6000);
    }

    void addFxToSelection(const std::string &payload) {
        std::set<int> targets = selMulti_;
        if (sel_ >= 0)
            targets.insert(sel_);
        if (targets.empty()) {
            statusBar()->showMessage(QStringLiteral("先在时间轴上选片段（Ctrl 点多选 / Shift 连选），再拖效果进来"));
            return;
        }
        for (int i : targets)
            addFxPayload(i, payload);
    }

    void fxContextMenu(const QPoint &p) {
        QTreeWidgetItem *it = fxTree_->itemAt(p);
        if (!it)
            return;
        QVariant d = it->data(0, Qt::UserRole);
        if (!d.isValid())
            return;
        if (sel_ < 0 || sel_ >= (int)tl_.clips.size())
            return;
        int k = d.toInt();
        QMenu m(this);
        bool on = it->text(1) == QStringLiteral("启用");
        QAction *tg = m.addAction(on ? QStringLiteral("停用") : QStringLiteral("启用"));
        QAction *rm = m.addAction(QStringLiteral("从这个片段移除"));
        m.addSeparator();
        QAction *all = m.addAction(QStringLiteral("从所有选中片段移除"));
        QAction *ch = m.exec(fxTree_->viewport()->mapToGlobal(p));
        if (!ch)
            return;
        std::string targetPath;
        {
            auto &c = tl_.clips[sel_];
            if (k >= 0 && k < (int)c.fx.size())
                targetPath = c.fx[k].plugin_path;
        }
        if (ch == tg) {
            auto &c = tl_.clips[sel_];
            if (k >= 0 && k < (int)c.fx.size())
                c.fx[k].enabled = !c.fx[k].enabled;
        } else if (ch == rm) {
            auto &c = tl_.clips[sel_];
            if (k >= 0 && k < (int)c.fx.size())
                c.fx.erase(c.fx.begin() + k);
        } else if (ch == all && !targetPath.empty()) {
            std::set<int> targets = selMulti_;
            if (sel_ >= 0)
                targets.insert(sel_);
            for (int i : targets) {
                auto &c = tl_.clips[i];
                for (auto itr = c.fx.begin(); itr != c.fx.end();)
                    itr = (itr->plugin_path == targetPath) ? c.fx.erase(itr) : itr + 1;
            }
        } else {
            return;
        }
        dirty_ = true;
        saveSidecar();
        fillEffectControls();
    }

    bool eventFilter(QObject *obj, QEvent *ev) override {
        if (fxTree_ && (obj == fxTree_ || obj == fxTree_->viewport())) {
            const QString fmt = QStringLiteral("application/x-apoe-fx");
            const QString libFmt = QStringLiteral("application/x-apoe-fxlib");
            if (ev->type() == QEvent::DragEnter || ev->type() == QEvent::DragMove) {
                auto *de = static_cast<QDragMoveEvent *>(ev);
                if (de->mimeData() && (de->mimeData()->hasFormat(fmt) ||
                                       de->mimeData()->hasFormat(libFmt))) {
                    de->acceptProposedAction();
                    return true;
                }
            } else if (ev->type() == QEvent::Drop) {
                auto *de = static_cast<QDropEvent *>(ev);
                if (!de->mimeData())
                    return QMainWindow::eventFilter(obj, ev);
                if (de->mimeData()->hasFormat(libFmt)) {
                    const QByteArray d = de->mimeData()->data(libFmt);
                    applyBuiltinFx(sel_, std::string(d.constData(), (size_t)d.size()));
                    de->acceptProposedAction();
                    return true;
                }
                if (de->mimeData()->hasFormat(fmt)) {
                    addFxToSelection(std::string(de->mimeData()->data(fmt).constData(),
                                                 (size_t)de->mimeData()->data(fmt).size()));
                    de->acceptProposedAction();
                    return true;
                }
            }
        }
        return QMainWindow::eventFilter(obj, ev);
    }

    void fillEffectControls() {
        filling_ = true;
        fxTree_->blockSignals(true);
        fxTree_->clear();
        if (!hasProj_) {
            endFill();
            return;
        }
        if (sel_ < 0 || sel_ >= (int)tl_.clips.size()) {
            auto *hint = new QTreeWidgetItem(fxTree_);
            hint->setText(0, QStringLiteral("在时间轴上点一个片段"));
            hint->setForeground(0, QColor("#6b6b6b"));
            endFill();
            return;
        }
        const pr::Clip &c = tl_.clips[sel_];
        pr::ClipState st = pr::state_at(c, pos_);

        auto *root = new QTreeWidgetItem(fxTree_);
        root->setText(0, QString::fromStdString(c.name()));
        root->setForeground(0, QColor(kText));
        root->setExpanded(true);

        auto addFx = [&](const QString &name) {
            auto *it = new QTreeWidgetItem(root);
            it->setText(0, name);
            it->setForeground(0, QColor("#bfbfbf"));
            return it;
        };
        // 参数行：名字 + 可编辑的当前值 + 关键帧数（◀ ◆ ▶ 按钮在面板工具行上，
        // 作用于当前选中的这一行）
        auto addParam = [&](QTreeWidgetItem *parent, const QString &key, const QString &name,
                            const QString &val, int kf) {
            auto *it = new QTreeWidgetItem(parent);
            it->setText(0, name);
            it->setText(1, val);
            it->setForeground(1, QColor("#dcdfe4"));
            it->setFlags(it->flags() | Qt::ItemIsEditable);
            it->setData(0, Qt::UserRole + 1, key);
            it->setText(2, kf > 0 ? QString("◆ %1").arg(kf) : QString("—"));
            it->setForeground(2, kf > 0 ? QColor("#e0c060") : QColor("#666666"));
            it->setToolTip(2, QStringLiteral("点这一行，再用上面的 ◀ ◆ ▶ 打点/跳转"));
            return it;
        };

        auto *motion = addFx(QStringLiteral("运动"));
        addParam(motion, QStringLiteral("pos"), QStringLiteral("位置"),
                 QString("%1, %2").arg(st.pos_x, 0, 'f', 3).arg(st.pos_y, 0, 'f', 3),
                 (int)c.anim_pos.size());
        addParam(motion, QStringLiteral("scale"), QStringLiteral("缩放"),
                 QString("%1%").arg(st.scale, 0, 'f', 2), (int)c.anim_scale.size());
        addParam(motion, QStringLiteral("scale_w"), QStringLiteral("宽度"),
                 QString("%1%").arg(st.scale_w, 0, 'f', 2), (int)c.anim_scale_w.size());
        addParam(motion, QStringLiteral("rotation"), QStringLiteral("旋转"),
                 QString("%1°").arg(st.rotation, 0, 'f', 2), (int)c.anim_rotation.size());
        addParam(motion, QStringLiteral("anchor"), QStringLiteral("锚点"),
                 QString("%1, %2").arg(st.anchor_x, 0, 'f', 3).arg(st.anchor_y, 0, 'f', 3),
                 (int)c.anim_anchor.size());
        motion->setExpanded(true);

        auto *op = addFx(QStringLiteral("不透明度"));
        addParam(op, QStringLiteral("opacity"), QStringLiteral("不透明度"),
                 QString("%1%").arg(st.opacity, 0, 'f', 1), (int)c.anim_opacity.size());
        op->setExpanded(true);

        if (!c.time_map.empty()) {
            auto *tr = addFx(QStringLiteral("时间重映射"));
            pr::ClipState unused;
            (void)unused;
            addParam(tr, QStringLiteral("timewarp"), QStringLiteral("源时间"),
                     QString("%1 s").arg(pr::source_time_at(c, pos_), 0, 'f', 4),
                     (int)c.time_map.size());
        }

        // 片段基础信息挂在根节点第二列
        root->setText(1, QString("%1 → %2 s").arg(c.start, 0, 'f', 2).arg(c.end, 0, 'f', 2));
        if (c.speed != 100.0)
            root->setText(2, QString("变速 %1%").arg(c.speed, 0, 'f', 1));
        // --- 已挂的效果插件（拖进来 / 右键启用移除）---
        auto *fxRoot = new QTreeWidgetItem(fxTree_);
        fxRoot->setText(0, QStringLiteral("效果插件"));
        fxRoot->setForeground(0, QColor("#9cdcfe"));
        fxRoot->setExpanded(true);
        if (c.fx.empty()) {
            auto *hint = new QTreeWidgetItem(fxRoot);
            hint->setText(0, QStringLiteral("（把效果拖到这里，或拖到时间轴的片段上）"));
            hint->setForeground(0, QColor("#6b6b6b"));
        }
        for (int k = 0; k < (int)c.fx.size(); ++k) {
            const auto &a = c.fx[k];
            auto *it = new QTreeWidgetItem(fxRoot);
            it->setText(0, QString::fromStdString(a.plugin_name.empty() ? a.plugin_path : a.plugin_name));
            it->setText(1, a.enabled ? QStringLiteral("启用") : QStringLiteral("停用"));
            it->setData(0, Qt::UserRole, k);
            it->setForeground(0, QColor(a.enabled ? "#e8e8e8" : "#6b6b6b"));
            it->setToolTip(0, QString::fromStdString(a.plugin_path));
            for (auto &kv : a.params) {
                auto *pp = new QTreeWidgetItem(it);
                pp->setText(0, QString::fromStdString(kv.first));
                pp->setText(1, QString::fromStdString(kv.second));
                pp->setForeground(0, QColor("#c8c8c8"));
            }
            it->setExpanded(true);
        }
        // 刷新后把当前参数行选回去（◀ ◆ ▶ 要接着作用于同一行）
        if (!curParamKey_.isEmpty()) {
            for (int i = 0; i < fxTree_->topLevelItemCount(); ++i) {
                QTreeWidgetItem *top = fxTree_->topLevelItem(i);
                if (!top)
                    continue;
                for (int j = 0; j < top->childCount(); ++j) {
                    QTreeWidgetItem *ch = top->child(j);
                    if (ch && ch->data(0, Qt::UserRole + 1).toString() == curParamKey_) {
                        fxTree_->setCurrentItem(ch);
                        break;
                    }
                }
            }
        }
        endFill();
    }

    void endFill() {
        fxTree_->blockSignals(false);
        filling_ = false;
    }

    // ── 参数 / 关键帧 ──
    pr::Anim *animPtr(pr::Clip &c, const QString &key) {
        if (key == QStringLiteral("pos")) return &c.anim_pos;
        if (key == QStringLiteral("anchor")) return &c.anim_anchor;
        if (key == QStringLiteral("scale")) return &c.anim_scale;
        if (key == QStringLiteral("scale_w")) return &c.anim_scale_w;
        if (key == QStringLiteral("rotation")) return &c.anim_rotation;
        if (key == QStringLiteral("opacity")) return &c.anim_opacity;
        if (key == QStringLiteral("timewarp")) return &c.time_map;
        return nullptr;
    }
    static bool isPairKey(const QString &key) {
        return key == QStringLiteral("pos") || key == QStringLiteral("anchor");
    }
    void setStaticPair(pr::Clip &c, const QString &key, double a, double b) {
        if (key == QStringLiteral("pos")) { c.pos_x = a; c.pos_y = b; }
        else if (key == QStringLiteral("anchor")) { c.anchor_x = a; c.anchor_y = b; }
    }
    void setStaticScalar(pr::Clip &c, const QString &key, double v) {
        if (key == QStringLiteral("scale")) c.scale = v;
        else if (key == QStringLiteral("scale_w")) c.scale_w = v;
        else if (key == QStringLiteral("rotation")) c.rotation = v;
        else if (key == QStringLiteral("opacity")) c.opacity = v;
    }
    void currentValue(const pr::Clip &c, const QString &key, double &a, double &b) {
        pr::ClipState st = pr::state_at(c, pos_);
        if (key == QStringLiteral("pos")) { a = st.pos_x; b = st.pos_y; }
        else if (key == QStringLiteral("anchor")) { a = st.anchor_x; b = st.anchor_y; }
        else if (key == QStringLiteral("scale")) { a = st.scale; b = 0; }
        else if (key == QStringLiteral("scale_w")) { a = st.scale_w; b = 0; }
        else if (key == QStringLiteral("rotation")) { a = st.rotation; b = 0; }
        else if (key == QStringLiteral("opacity")) { a = st.opacity; b = 0; }
        else if (key == QStringLiteral("timewarp")) { a = pr::source_time_at(c, pos_); b = 0; }
        else { a = b = 0; }
    }
    double relTime(const pr::Clip &c) {
        return qBound(0.0, pos_ - c.start, qMax(0.001, c.end - c.start));
    }
    // remove=true 删掉当前位置的 key；否则插入/更新
    bool upsertKey(int idx, const QString &key, double a, double b, bool remove) {
        if (idx < 0 || idx >= (int)tl_.clips.size())
            return false;
        auto &c = tl_.clips[idx];
        pr::Anim *anim = animPtr(c, key);
        if (!anim)
            return false;
        const double rel = relTime(c);
        auto it = std::find_if(anim->keys.begin(), anim->keys.end(),
                               [&](const pr::Key &k) { return qAbs(k.t - rel) < 1e-3; });
        if (remove) {
            if (it == anim->keys.end())
                return false;
            anim->keys.erase(it);
        } else if (it != anim->keys.end()) {
            it->v = a;
            it->v2 = b;
        } else {
            pr::Key k;
            k.t = rel;
            k.v = a;
            k.v2 = b;
            anim->keys.push_back(k);
            std::sort(anim->keys.begin(), anim->keys.end(),
                      [](const pr::Key &x, const pr::Key &y) { return x.t < y.t; });
        }
        dirty_ = true;
        return true;
    }
    bool hasKeyHere(const pr::Clip &c, const QString &key) {
        pr::Clip *pc = const_cast<pr::Clip *>(&c);
        pr::Anim *anim = animPtr(*pc, key);
        if (!anim)
            return false;
        const double rel = qBound(0.0, pos_ - c.start, qMax(0.001, c.end - c.start));
        for (const auto &k : anim->keys)
            if (qAbs(k.t - rel) < 1e-3)
                return true;
        return false;
    }
    // 工具行上的 ◀ ◆ ▶：dir=-1 上一个、0 添加/删除、+1 下一个
    void keyStepByUi(int dir) {
        blog(LOG_INFO, "[apoe] 三键按下 dir=%d key=%s sel=%d", dir, curParamKey_.toUtf8().constData(), sel_);
        if (sel_ < 0 || sel_ >= (int)tl_.clips.size()) {
            statusBar()->showMessage(QStringLiteral("先在时间轴上点一个片段"), 3000);
            return;
        }
        if (curParamKey_.isEmpty()) {
            statusBar()->showMessage(
                QStringLiteral("先在效果控件里点一行参数（位置/缩放/旋转…），按钮对标它生效"), 4000);
            return;
        }
        if (dir == 0)
            keyToggle(sel_, curParamKey_);
        else
            keyStep(sel_, curParamKey_, dir);
    }

    // ◀ ▶：跳到该参数的上/下一个关键帧
    void keyStep(int idx, const QString &key, int dir) {
        if (idx < 0 || idx >= (int)tl_.clips.size())
            return;
        auto &c = tl_.clips[idx];
        pr::Anim *anim = animPtr(c, key);
        if (!anim || anim->keys.empty()) {
            statusBar()->showMessage(QStringLiteral("这个参数还没有关键帧：点 ◆ 打第一个"), 4000);
            return;
        }
        const double rel = relTime(c);
        const pr::Key *best = nullptr;
        for (const auto &k : anim->keys) {
            if (dir > 0 && k.t > rel + 1e-3 && (!best || k.t < best->t)) best = &k;
            if (dir < 0 && k.t < rel - 1e-3 && (!best || k.t > best->t)) best = &k;
        }
        if (!best) {
            statusBar()->showMessage(dir > 0 ? QStringLiteral("已经是最后一个关键帧")
                                             : QStringLiteral("已经是第一个关键帧"), 3000);
            return;
        }
        seek(c.start + best->t);
    }
    // ◆：当前位置有就删，没有就加
    void keyToggle(int idx, const QString &key) {
        blog(LOG_INFO, "[apoe] keyToggle idx=%d key=%s", idx, key.toUtf8().constData());
        if (idx < 0 || idx >= (int)tl_.clips.size())
            return;
        auto &c = tl_.clips[idx];
        if (!animPtr(c, key))
            return;
        if (hasKeyHere(c, key)) {
            upsertKey(idx, key, 0, 0, true);
            statusBar()->showMessage(QStringLiteral("已删除当前时间的关键帧"), 3000);
        } else {
            double a = 0, b = 0;
            currentValue(c, key, a, b);
            upsertKey(idx, key, a, b, false);
            int n = (int)animPtr(c, key)->keys.size();
            statusBar()->showMessage(QStringLiteral("已添加关键帧（该参数共 %1 个）").arg(n), 3000);
        }
        fillEffectControls();
        requestFrame(true);
        tlv_->update();
    }
    // 值被编辑：有关键帧或自动记录器开着 -> 落关键帧，否则改静态值
    void onParamEdited(QTreeWidgetItem *it) {
        if (filling_ || !it || sel_ < 0 || sel_ >= (int)tl_.clips.size())
            return;
        const QString key = it->data(0, Qt::UserRole + 1).toString();
        if (key.isEmpty())
            return;
        auto &c = tl_.clips[sel_];
        pr::Anim *anim = animPtr(c, key);
        if (!anim)
            return;
        QRegularExpression re(QStringLiteral("-?\d+(?:\.\d+)?"));
        auto ms = re.globalMatch(it->text(1));
        std::vector<double> nums;
        while (ms.hasNext())
            nums.push_back(ms.next().captured(0).toDouble());
        if (nums.empty())
            return;
        const double a = nums[0];
        const double b = nums.size() > 1 ? nums[1] : 0.0;
        if (!anim->keys.empty() || autoKey_) {
            upsertKey(sel_, key, a, b, false);
        } else if (isPairKey(key)) {
            setStaticPair(c, key, a, b);
            dirty_ = true;
        } else {
            setStaticScalar(c, key, a);
            dirty_ = true;
        }
        fillEffectControls();
        requestFrame(true);
        tlv_->update();
    }
    // 参数行右侧的三个按钮
    QWidget *makeParamKeys(const QString &key) {
        auto *w = new QWidget;
        auto *h = new QHBoxLayout(w);
        h->setContentsMargins(0, 0, 2, 0);
        h->setSpacing(1);
        auto mk = [&](const QString &txt, const QString &tip) {
            auto *b = new QToolButton(w);
            b->setText(txt);
            b->setToolTip(tip);
            b->setAutoRaise(true);
            b->setFixedSize(20, 18);
            b->setStyleSheet(
                "QToolButton{color:#c8c8c8;border:none;background:transparent}"
                "QToolButton:hover{background:#3a3a3a;border-radius:3px}");
            h->addWidget(b);
            return b;
        };
        auto *prev = mk(QStringLiteral("◀"), QStringLiteral("上一个关键帧"));
        auto *kf = mk(QStringLiteral("◆"), QStringLiteral("添加 / 删除当前时间的关键帧"));
        auto *next = mk(QStringLiteral("▶"), QStringLiteral("下一个关键帧"));
        h->addStretch(1);
        connect(prev, &QToolButton::clicked, this, [this, key] { keyStep(sel_, key, -1); });
        connect(kf, &QToolButton::clicked, this, [this, key] { keyToggle(sel_, key); });
        connect(next, &QToolButton::clicked, this, [this, key] { keyStep(sel_, key, +1); });
        return w;
    }

    // ── 渲染线程 ──
    void startWorker() {
        worker_ = std::thread([this] {
            for (;;) {
                double t;
                pr::Timeline snap;
                {
                    std::unique_lock<std::mutex> lk(wm_);
                    wcv_.wait(lk, [this] { return wQuit_ || wHas_; });
                    if (wQuit_)
                        break;
                    t = wT_;
                    wHas_ = false;
                    snap = tl_;
                }
                QElapsedTimer et;
                et.start();
                QMetaObject::invokeMethod(
                    this,
                    [this] { mon_->setStatus(QStringLiteral("渲染中…")); },
                    Qt::QueuedConnection);

                pr::ComposeOpts opt;
                opt.canvas_w = previewW_;
                opt.canvas_h = previewH_;
                opt.proxy_dir = proxy_dir_.toStdString();
                std::vector<uint8_t> buf;
                std::string err;
                bool ok = pr::compose_frame(snap, t, opt, buf, err);
                if (ok && !buf.empty()) {
                    int w = opt.canvas_w > 0 ? opt.canvas_w : snap.width;
                    int h = opt.canvas_h > 0 ? opt.canvas_h : snap.height;
                    if (w <= 0 || h <= 0) {
                        w = snap.width;
                        h = snap.height;
                    }
                    QImage img((const uchar *)buf.data(), w, h, w * 4, QImage::Format_RGBA8888);
                    QImage copy = img.copy();
                    qint64 ms = et.elapsed();
                    QMetaObject::invokeMethod(
                        this,
                        [this, copy, t, ms] {
                            mon_->setFrame(copy, t);
                            mon_->setStatus(QString("t=%1s · %2×%3 · %4 ms")
                                                .arg(t, 0, 'f', 2)
                                                .arg(copy.width())
                                                .arg(copy.height())
                                                .arg(ms));
                        },
                        Qt::QueuedConnection);
                } else {
                    QString e = QString::fromStdString(err);
                    QMetaObject::invokeMethod(
                        this,
                        [this, e] {
                            mon_->setStatus(QStringLiteral("合成失败：%1").arg(e));
                        },
                        Qt::QueuedConnection);
                }
            }
        });
    }

    void stopWorker() {
        {
            std::lock_guard<std::mutex> lk(wm_);
            wQuit_ = true;
        }
        wcv_.notify_all();
        if (worker_.joinable())
            worker_.join();
    }

    void requestFrame(bool latest) {
        if (!hasProj_)
            return;
        (void)latest;
        {
            std::lock_guard<std::mutex> lk(wm_);
            wT_ = pos_;
            wHas_ = true;
        }
        wcv_.notify_one();
    }

    void dumpFrame() {
        if (!hasProj_)
            return;
        QString f = QFileDialog::getSaveFileName(this, QStringLiteral("保存当前帧"), "frame.png",
                                                QStringLiteral("PNG (*.png)"));
        if (f.isEmpty())
            return;
        pr::ComposeOpts opt;
        opt.canvas_w = 0;
        opt.canvas_h = 0;
        opt.proxy_dir = proxy_dir_.toStdString();
        std::vector<uint8_t> buf;
        std::string err;
        if (!pr::compose_frame(tl_, pos_, opt, buf, err)) {
            QMessageBox::warning(this, QStringLiteral("渲染失败"), QString::fromStdString(err));
            return;
        }
        QImage img((const uchar *)buf.data(), tl_.width, tl_.height, tl_.width * 4, QImage::Format_RGBA8888);
        if (img.save(f))
            statusBar()->showMessage(QStringLiteral("已保存 %1").arg(f), 5000);
        else
            QMessageBox::warning(this, QStringLiteral("保存失败"), f);
    }
};

PrEditor *gEditor = nullptr;

// ───────────────────────── 源右键菜单注入 ─────────────────────────
// OBS 没有给插件留源右键菜单的扩展点，但源列表就是个普通 QListWidget，
// 右键弹的是普通 QMenu。这里装一个 QApplication 级事件过滤器，在 QMenu
// 显示后补一项「剪辑编辑器…」（只补同时含「属性」「滤镜」的那个菜单）。
static bool menuTextIs(const QString &text, const char *zh, const char *en)
{
    return text.contains(QString::fromUtf8(zh), Qt::CaseInsensitive) ||
           text.contains(QString::fromLatin1(en), Qt::CaseInsensitive);
}

// 精确匹配（去掉 & 助记符）：中文版「属性」在部分打包里译成「设置」，两个都认
static bool menuTextExact(const QString &text, const char *zh, const char *en)
{
    QString t = text;
    t.remove(QChar('&'));
    t = t.trimmed();
    return t == QString::fromUtf8(zh) || t.compare(QString::fromLatin1(en), Qt::CaseInsensitive) == 0;
}

static bool isPropsItem(const QString &t)
{
    return menuTextExact(t, "属性", "Properties") || menuTextExact(t, "设置", "Settings");
}

static void decorate_source_menu(QMenu *menu)
{
    if (!menu || menu->property("apoe_injected").toBool())
        return;
    bool hasProps = false, hasFilters = false;
    for (QAction *a : menu->actions()) {
        const QString t = a->text();
        if (isPropsItem(t))
            hasProps = true;
        if (menuTextIs(t, "滤镜", "Filters"))
            hasFilters = true;
    }
    if (!hasProps || !hasFilters)
        return;
    blog(LOG_INFO, "[prproj] 源右键菜单已注入「剪辑编辑器…」");
    menu->setProperty("apoe_injected", true);

    auto *act = new QAction(QStringLiteral("剪辑编辑器…"), menu);
    act->setObjectName("apoe_open_editor_action");
    // 插到「属性」上方，跟 OBS 自家的源操作放一起
    QAction *before = nullptr;
    for (QAction *a : menu->actions()) {
        if (menuTextIs(a->text(), "滤镜", "Filters")) {
            before = a;
            break;
        }
    }
    if (before)
        menu->insertAction(before, act);
    else
        menu->addAction(act);

    QObject::connect(act, &QAction::triggered, menu, [] {
        std::string p, m, x;
        apoe_last_project(p, m, x);
        open_editor(p.c_str(), m.c_str(), x.c_str());
    });
}

class SourceMenuHook : public QObject {
public:
    bool eventFilter(QObject *obj, QEvent *ev) override
    {
        if (ev->type() == QEvent::Show) {
            if (auto *menu = qobject_cast<QMenu *>(obj)) {
                QTimer::singleShot(0, menu, [menu] { decorate_source_menu(menu); });
            }
        }
        return QObject::eventFilter(obj, ev);
    }
};

SourceMenuHook *gMenuHook = nullptr;

}  // namespace

void open_editor(const char *project_path, const char *media_root, const char *proxy_dir) {
    if (!gEditor) {
        gEditor = new PrEditor;
        gEditor->setAttribute(Qt::WA_DeleteOnClose, false);
        gEditor->showMaximized();  // PR 也是最大化用，平板屏幕小更明显
    } else {
        gEditor->show();
    }
    gEditor->raise();
    gEditor->activateWindow();
    if (project_path && *project_path) {
        gEditor->loadProject(QString::fromUtf8(project_path), QString::fromUtf8(media_root ? media_root : ""),
                             QString::fromUtf8(proxy_dir ? proxy_dir : ""));
    } else if (gEditor->windowTitle().isEmpty()) {
        gEditor->setWindowTitle(QStringLiteral("APOE 剪辑编辑器"));
    }
}

void install_source_menu_hook()
{
    if (gMenuHook)
        return;
    if (!qApp) {
        QTimer::singleShot(500, [] { install_source_menu_hook(); });
        return;
    }
    gMenuHook = new SourceMenuHook;
    qApp->installEventFilter(gMenuHook);
}

}  // namespace apoe
