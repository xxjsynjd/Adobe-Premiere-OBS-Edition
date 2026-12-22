// ONNX 推理面板实现。
//
// 这版刻意只做"能看、能验证"的事情：
//   加载模型 → 看实际挂上的 provider → 对当前帧真跑一次 → 出 mask 预览和覆盖率。
// 逐帧抠像（每帧推理后合进画面）还没接，UI 上明确标着，不假装已生效。
#include "onnx_panel.hpp"

#include "../onnx/onnx_cfg_file.hpp"
#include "../onnx/onnx_session.hpp"
#include "../onnx/onnx_stage.hpp"

#include <QComboBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QSpacerItem>
#include <QSpinBox>
#include <QScrollArea>
#include <QVBoxLayout>
#include <QCheckBox>
#include <QDoubleSpinBox>
#include <QTimer>

#include <cmath>
#include <memory>
#include <vector>

namespace apoe {
namespace editor {
namespace {

class OnnxPanel : public QWidget {
public:
    OnnxPanel(QWidget *parent, std::function<bool(QImage &)> grab)
        : QWidget(parent), grab_(std::move(grab)) {
        buildUi();
        loadSettings();
        // 面板一打开就把环境探一遍，省得用户点半天才发现没装 dll
        probeRuntime();
    }

    ~OnnxPanel() override { saveSettings(); }

private:
    std::function<bool(QImage &)> grab_;
    apoe::onnx::Session sess_;

    QLineEdit *modelEdit_ = nullptr;
    QComboBox *provBox_ = nullptr;
    QSpinBox *devSpin_ = nullptr;
    QSpinBox *thrSpin_ = nullptr;
    QLabel *envLabel_ = nullptr;
    QLabel *infoLabel_ = nullptr;
    QLabel *resultLabel_ = nullptr;
    QLabel *preview_ = nullptr;
    QComboBox *stageBox_ = nullptr;
    QSpinBox *everySpin_ = nullptr;
    QSpinBox *maxSideSpin_ = nullptr;
    QDoubleSpinBox *strengthSpin_ = nullptr;
    QCheckBox *alphaChk_ = nullptr;
    QCheckBox *rgbChk_ = nullptr;
    QLabel *liveLabel_ = nullptr;
    QTimer *liveTimer_ = nullptr;
    QPushButton *applyBtn_ = nullptr;
    QPushButton *loadBtn_ = nullptr;
    QPushButton *runBtn_ = nullptr;
    QPushButton *saveBtn_ = nullptr;

    QImage lastMask_;   // 灰度 mask 预览
    double lastCov_ = 0;
    double lastMs_ = 0;

    void buildUi() {
        // 内容放进滚动区：不然这几个 GroupBox 叠起来的 minimumSizeHint 会把
        // 整个 dock（进而整个窗口）的最小高度顶到 1185 —— 4K 屏也压不下来。
        auto *outer = new QVBoxLayout(this);
        outer->setContentsMargins(0, 0, 0, 0);
        auto *sa = new QScrollArea(this);
        sa->setWidgetResizable(true);
        sa->setFrameShape(QFrame::NoFrame);
        auto *host = new QWidget;
        auto *v = new QVBoxLayout(host);
        v->setContentsMargins(8, 8, 8, 8);
        v->setSpacing(6);

        auto *envBox = new QGroupBox(QStringLiteral("运行环境"));
        auto *ev = new QVBoxLayout(envBox);
        envLabel_ = new QLabel(QStringLiteral("未检测"));
        envLabel_->setWordWrap(true);
        auto *probeBtn = new QPushButton(QStringLiteral("重新检测"));
        connect(probeBtn, &QPushButton::clicked, this, [this] { probeRuntime(); });
        ev->addWidget(envLabel_);
        ev->addWidget(probeBtn);
        v->addWidget(envBox);

        // ── 管线使用：决定 ONNX 到底在哪一步生效 ──
        auto *pBox = new QGroupBox(QStringLiteral("在管线里使用"));
        auto *pv = new QVBoxLayout(pBox);

        auto *pf = new QFormLayout;
        stageBox_ = new QComboBox;
        stageBox_->addItem(QStringLiteral("关闭（只做手动试跑）"));
        stageBox_->addItem(QStringLiteral("解码后（降噪 / 超分这类改像素）"));
        stageBox_->addItem(QStringLiteral("渲染时（抠像 mask → A 通道）"));
        stageBox_->addItem(QStringLiteral("解码后 + 渲染时"));
        pf->addRow(QStringLiteral("作用阶段"), stageBox_);

        auto *nrRow = new QHBoxLayout;
        everySpin_ = new QSpinBox;
        everySpin_->setRange(1, 30);
        everySpin_->setPrefix(QStringLiteral("每 "));
        everySpin_->setSuffix(QStringLiteral(" 帧"));
        everySpin_->setValue(2);
        maxSideSpin_ = new QSpinBox;
        maxSideSpin_->setRange(0, 4096);
        maxSideSpin_->setSingleStep(64);
        maxSideSpin_->setPrefix(QStringLiteral("长边 "));
        maxSideSpin_->setSpecialValueText(QStringLiteral("原尺寸"));
        maxSideSpin_->setValue(640);
        nrRow->addWidget(everySpin_);
        nrRow->addWidget(maxSideSpin_);
        pf->addRow(QStringLiteral("节流"), nrRow);

        strengthSpin_ = new QDoubleSpinBox;
        strengthSpin_->setRange(0.0, 1.0);
        strengthSpin_->setSingleStep(0.05);
        strengthSpin_->setValue(1.0);
        pf->addRow(QStringLiteral("混回强度"), strengthSpin_);
        pv->addLayout(pf);

        alphaChk_ = new QCheckBox(QStringLiteral("单通道输出写进 A 通道（抠像）"));
        alphaChk_->setChecked(true);
        rgbChk_ = new QCheckBox(QStringLiteral("三通道输出替换 RGB（此模型是滤镜类才勾）"));
        pv->addWidget(alphaChk_);
        pv->addWidget(rgbChk_);

        applyBtn_ = new QPushButton(QStringLiteral("应用并启用"));
        connect(applyBtn_, &QPushButton::clicked, this, [this] { applyToPipeline(); });
        pv->addWidget(applyBtn_);

        liveLabel_ = new QLabel(QStringLiteral("未启用"));
        liveLabel_->setWordWrap(true);
        liveLabel_->setStyleSheet(QStringLiteral("color:#8a8a8a"));
        pv->addWidget(liveLabel_);
        v->addWidget(pBox);

        liveTimer_ = new QTimer(this);
        liveTimer_->setInterval(700);
        connect(liveTimer_, &QTimer::timeout, this, [this] { refreshLive(); });
        liveTimer_->start();

        auto *mBox = new QGroupBox(QStringLiteral("模型"));
        auto *mf = new QFormLayout(mBox);
        auto *row = new QHBoxLayout;
        modelEdit_ = new QLineEdit;
        modelEdit_->setPlaceholderText(QStringLiteral("选择 .onnx（如抠像模型 u2net / rvm / isnet）"));
        auto *browse = new QPushButton(QStringLiteral("浏览…"));
        connect(browse, &QPushButton::clicked, this, [this] {
            QString f = QFileDialog::getOpenFileName(this, QStringLiteral("选择 ONNX 模型"), QString(),
                                                     QStringLiteral("ONNX 模型 (*.onnx);;所有文件 (*)"));
            if (!f.isEmpty())
                modelEdit_->setText(f);
        });
        row->addWidget(modelEdit_, 1);
        row->addWidget(browse);
        mf->addRow(QStringLiteral("模型文件"), row);

        provBox_ = new QComboBox;
        provBox_->addItem(QStringLiteral("自动（GPU 优先）"));
        for (const auto &p : apoe::onnx::known_providers())
            provBox_->addItem(QString::fromStdString(p));
        mf->addRow(QStringLiteral("推理后端"), provBox_);

        auto *nr = new QHBoxLayout;
        devSpin_ = new QSpinBox;
        devSpin_->setRange(0, 15);
        devSpin_->setPrefix(QStringLiteral("设备 "));
        thrSpin_ = new QSpinBox;
        thrSpin_->setRange(0, 64);
        thrSpin_->setSpecialValueText(QStringLiteral("线程 自动"));
        nr->addWidget(devSpin_);
        nr->addWidget(thrSpin_);
        mf->addItem(new QSpacerItem(0, 0, QSizePolicy::Minimum, QSizePolicy::Expanding));
        mf->addRow(QStringLiteral("资源"), nr);

        loadBtn_ = new QPushButton(QStringLiteral("加载模型"));
        connect(loadBtn_, &QPushButton::clicked, this, [this] { loadModel(); });
        mf->addRow(loadBtn_);
        v->addWidget(mBox);

        auto *iBox = new QGroupBox(QStringLiteral("模型信息"));
        auto *iv = new QVBoxLayout(iBox);
        infoLabel_ = new QLabel(QStringLiteral("尚未加载"));
        infoLabel_->setWordWrap(true);
        infoLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
        iv->addWidget(infoLabel_);
        v->addWidget(iBox);

        auto *rBox = new QGroupBox(QStringLiteral("对当前帧试跑"));
        auto *rv = new QVBoxLayout(rBox);
        auto *rr = new QHBoxLayout;
        runBtn_ = new QPushButton(QStringLiteral("推理当前帧"));
        runBtn_->setEnabled(false);
        saveBtn_ = new QPushButton(QStringLiteral("导出 mask…"));
        saveBtn_->setEnabled(false);
        connect(runBtn_, &QPushButton::clicked, this, [this] { runOnce(); });
        connect(saveBtn_, &QPushButton::clicked, this, [this] { saveMask(); });
        rr->addWidget(runBtn_);
        rr->addWidget(saveBtn_);
        rv->addLayout(rr);

        resultLabel_ = new QLabel(QStringLiteral("—"));
        resultLabel_->setWordWrap(true);
        rv->addWidget(resultLabel_);

        preview_ = new QLabel;
        preview_->setMinimumHeight(120);
        preview_->setAlignment(Qt::AlignCenter);
        preview_->setStyleSheet(QStringLiteral("background:#111;border:1px solid #333"));
        preview_->setText(QStringLiteral("mask 预览"));
        rv->addWidget(preview_, 1);

        auto *hint = new QLabel(QStringLiteral("提示：这里「推理当前帧」只做效果验证；"
                                              "要让每帧都生效，到上面「在管线里使用」里选阶段并应用。"));
        hint->setWordWrap(true);
        hint->setStyleSheet(QStringLiteral("color:#8a8a8a"));
        rv->addWidget(hint);
        v->addWidget(rBox, 1);

        sa->setWidget(host);
        outer->addWidget(sa);
    }

    // dock 里能被压到这么小，内容自己滚动
    QSize minimumSizeHint() const override { return QSize(260, 160); }

    // 把界面上的值收成一份 Cfg
    apoe::onnx::Cfg cfgFromUi() const {
        apoe::onnx::Cfg c;
        c.stage = apoe::onnx::stage_from_int(stageBox_->currentIndex());
        c.model_path = modelEdit_->text().trimmed().toStdString();
        c.provider = (provBox_->currentIndex() <= 0)
                         ? apoe::onnx::Provider::Auto
                         : apoe::onnx::provider_from_string(provBox_->currentText().toStdString());
        c.device_id = devSpin_->value();
        c.threads = thrSpin_->value();
        c.every_n = everySpin_->value();
        c.max_side = maxSideSpin_->value();
        c.strength = (float)strengthSpin_->value();
        c.alpha_mask = alphaChk_->isChecked();
        c.rgb_filter = rgbChk_->isChecked();
        return c;
    }

    void applyToPipeline() {
        apoe::onnx::Cfg c = cfgFromUi();
        if (c.stage != apoe::onnx::Stage::Off) {
            if (c.model_path.empty()) {
                QMessageBox::information(this, QStringLiteral("ONNX"),
                                         QStringLiteral("先选模型文件，否则管线里没有可跑的网络"));
                return;
            }
            if (!QFileInfo::exists(QString::fromStdString(c.model_path))) {
                QMessageBox::warning(this, QStringLiteral("ONNX"), QStringLiteral("模型文件不存在"));
                return;
            }
        }
        std::string err;
        if (!apoe::onnx::Runtime::get().configure(c, err)) {
            liveLabel_->setText(QStringLiteral("应用失败：%1").arg(QString::fromStdString(err)));
            liveLabel_->setStyleSheet(QStringLiteral("color:#e08080"));
            return;
        }
        std::string werr;
        apoe::onnx::save_cfg(apoe::onnx::default_cfg_path(), c, werr);
        saveSettings();
        refreshLive();
    }

    void refreshLive() {
        auto &rt = apoe::onnx::Runtime::get();
        auto st = rt.stats();
        if (!rt.active()) {
            liveLabel_->setText(QStringLiteral("未启用（管线里不会跑推理）"));
            liveLabel_->setStyleSheet(QStringLiteral("color:#8a8a8a"));
            return;
        }
        QString txt = QStringLiteral("已启用 · %1\n后端：%2\n已处理 %3 帧 / 跳过 %4 帧，最近 %5 ms，均值 %6 ms")
                          .arg(QString::fromUtf8(apoe::onnx::stage_name(rt.cfg().stage)))
                          .arg(QString::fromStdString(st.provider.empty() ? "?" : st.provider))
                          .arg((qulonglong)st.frames_done)
                          .arg((qulonglong)st.frames_skipped)
                          .arg(st.last_ms, 0, 'f', 1)
                          .arg(st.avg_ms, 0, 'f', 1);
        if (st.errors)
            txt += QStringLiteral("\n失败 %1 次：%2")
                       .arg((qulonglong)st.errors)
                       .arg(QString::fromStdString(st.last_error));
        liveLabel_->setText(txt);
        liveLabel_->setStyleSheet(st.errors ? QStringLiteral("color:#e0a05a")
                                            : QStringLiteral("color:#9fd0a0"));
    }

    void probeRuntime() {
        std::string ver, err;
        if (apoe::onnx::runtime_available(ver, err)) {
            envLabel_->setText(QStringLiteral("onnxruntime %1 可用").arg(QString::fromStdString(ver)));
            envLabel_->setStyleSheet(QStringLiteral("color:#9fd0a0"));
        } else {
            envLabel_->setText(QStringLiteral("不可用：%1").arg(QString::fromStdString(err)));
            envLabel_->setStyleSheet(QStringLiteral("color:#e0a05a"));
        }
    }

    void loadModel() {
        QString path = modelEdit_->text().trimmed();
        if (path.isEmpty()) {
            QMessageBox::information(this, QStringLiteral("ONNX"), QStringLiteral("先选模型文件"));
            return;
        }
        if (!QFileInfo::exists(path)) {
            QMessageBox::warning(this, QStringLiteral("ONNX"), QStringLiteral("文件不存在"));
            return;
        }
        apoe::onnx::Options o;
        o.model_path = path.toStdString();
        o.provider = apoe::onnx::provider_from_string(provBox_->currentText().toStdString());
        // 中文"自动（GPU 优先）"不是 provider 名，映射回 Auto
        if (provBox_->currentIndex() == 0)
            o.provider = apoe::onnx::Provider::Auto;
        o.device_id = devSpin_->value();
        o.threads = thrSpin_->value();
        o.verbose = true;

        std::string err;
        if (!sess_.load(o, err)) {
            infoLabel_->setText(QStringLiteral("加载失败：%1").arg(QString::fromStdString(err)));
            infoLabel_->setStyleSheet(QStringLiteral("color:#e08080"));
            runBtn_->setEnabled(false);
            return;
        }
        const auto &in = sess_.info();
        QString s = QStringLiteral("实际后端：%1\nORT：%2\n输入：%3  [%4]\n输出：%5  [%6]")
                        .arg(QString::fromStdString(in.provider_used))
                        .arg(QString::fromStdString(in.ort_version))
                        .arg(QString::fromStdString(in.input_name))
                        .arg(shapeText(in.input_shape))
                        .arg(QString::fromStdString(in.output_name))
                        .arg(shapeText(in.output_shape));
        infoLabel_->setText(s);
        infoLabel_->setStyleSheet(QStringLiteral("color:#9fd0a0"));
        runBtn_->setEnabled(true);
        saveSettings();
    }

    static QString shapeText(const std::vector<int64_t> &d) {
        QStringList p;
        for (auto v : d)
            p << (v < 0 ? QStringLiteral("?") : QString::number(v));
        return p.join(QStringLiteral(", "));
    }

    void runOnce() {
        if (!sess_.ready())
            return;
        QImage img;
        if (!grab_ || !grab_(img) || img.isNull()) {
            resultLabel_->setText(QStringLiteral("拿不到当前帧"));
            return;
        }
        // QImage → RGB planar float[0,1]
        QImage rgb = img.convertToFormat(QImage::Format_RGB888);
        const int w = rgb.width(), h = rgb.height();
        std::vector<float> planar((size_t)3 * w * h);
        for (int y = 0; y < h; ++y) {
            const uchar *line = rgb.constScanLine(y);
            for (int x = 0; x < w; ++x) {
                const uchar *px = line + x * 3;
                planar[(size_t)0 * w * h + (size_t)y * w + x] = px[0] / 255.f;
                planar[(size_t)1 * w * h + (size_t)y * w + x] = px[1] / 255.f;
                planar[(size_t)2 * w * h + (size_t)y * w + x] = px[2] / 255.f;
            }
        }
        std::vector<float> mask;
        std::string err;
        if (!sess_.infer_mask(planar.data(), w, h, mask, err)) {
            resultLabel_->setText(QStringLiteral("推理失败：%1").arg(QString::fromStdString(err)));
            return;
        }
        // mask 的尺寸可能和输入不同（模型固定尺寸）
        int mw = w, mh = h;
        if (mask.size() != (size_t)w * h) {
            // 反推：通常是方形或与模型输入同尺寸
            int side = (int)std::lround(std::sqrt((double)mask.size()));
            if ((size_t)side * side == mask.size()) {
                mw = mh = side;
            } else {
                const auto &sh = sess_.info().input_shape;
                if (sh.size() == 4 && sh[2] > 0 && sh[3] > 0) {
                    mh = (int)sh[2];
                    mw = (int)sh[3];
                }
            }
        }
        QImage m(mw, mh, QImage::Format_Grayscale8);
        size_t cov = 0;
        for (int y = 0; y < mh; ++y) {
            uchar *line = m.scanLine(y);
            for (int x = 0; x < mw; ++x) {
                size_t i = (size_t)y * mw + x;
                float v = i < mask.size() ? mask[i] : 0.f;
                line[x] = (uchar)qBound(0.0f, v * 255.f, 255.f);
                if (v > 0.5f)
                    ++cov;
            }
        }
        lastMask_ = m;
        lastCov_ = (double)cov / (double)((size_t)mw * mh);
        lastMs_ = sess_.avg_ms();

        preview_->setPixmap(QPixmap::fromImage(
            m.scaled(preview_->width() > 40 ? preview_->width() : 240,
                     preview_->height() > 40 ? preview_->height() : 160, Qt::KeepAspectRatio,
                     Qt::SmoothTransformation)));
        resultLabel_->setText(QStringLiteral("mask %1×%2，前景占比 %3%，本次约 %4 ms（均值 %5 ms，已跑 %6 次）")
                                  .arg(mw)
                                  .arg(mh)
                                  .arg(lastCov_ * 100.0, 0, 'f', 1)
                                  .arg(sess_.runs() ? lastMs_ : 0.0, 0, 'f', 1)
                                  .arg(lastMs_, 0, 'f', 1)
                                  .arg((qulonglong)sess_.runs()));
        saveBtn_->setEnabled(true);
    }

    void saveMask() {
        if (lastMask_.isNull())
            return;
        QString f = QFileDialog::getSaveFileName(this, QStringLiteral("导出 mask"), "mask.png",
                                                 QStringLiteral("PNG (*.png)"));
        if (f.isEmpty())
            return;
        if (lastMask_.save(f))
            resultLabel_->setText(QStringLiteral("已导出 %1（前景 %2%）")
                                      .arg(f)
                                      .arg(lastCov_ * 100.0, 0, 'f', 1));
    }

    void loadSettings() {
        apoe::onnx::Cfg c;
        std::string err;
        bool has = apoe::onnx::load_cfg(apoe::onnx::default_cfg_path(), c, err);
        if (has) {
            modelEdit_->setText(QString::fromStdString(c.model_path));
            int idx = 0;
            for (int k = 0; k < provBox_->count(); ++k)
                if (provBox_->itemText(k).toStdString() == apoe::onnx::provider_name(c.provider)) {
                    idx = k;
                    break;
                }
            provBox_->setCurrentIndex(idx);
            devSpin_->setValue(c.device_id);
            thrSpin_->setValue(c.threads);
            stageBox_->setCurrentIndex((int)c.stage);
            everySpin_->setValue(c.every_n);
            maxSideSpin_->setValue(c.max_side);
            strengthSpin_->setValue(c.strength);
            alphaChk_->setChecked(c.alpha_mask);
            rgbChk_->setChecked(c.rgb_filter);
        } else {
            // 兼容早期只存 QSettings 的版本
            QSettings st;
            modelEdit_->setText(st.value("apoe/onnx/model").toString());
            int pi = st.value("apoe/onnx/provider", 0).toInt();
            if (pi >= 0 && pi < provBox_->count())
                provBox_->setCurrentIndex(pi);
            devSpin_->setValue(st.value("apoe/onnx/device", 0).toInt());
            thrSpin_->setValue(st.value("apoe/onnx/threads", 0).toInt());
        }
        refreshLive();
    }

    void saveSettings() {
        QSettings st;
        st.setValue("apoe/onnx/model", modelEdit_->text());
        st.setValue("apoe/onnx/provider", provBox_->currentIndex());
        st.setValue("apoe/onnx/device", devSpin_->value());
        st.setValue("apoe/onnx/threads", thrSpin_->value());
    }
};

}  // namespace

QWidget *make_onnx_panel(QWidget *parent, std::function<bool(QImage &)> grab_frame) {
    return new OnnxPanel(parent, std::move(grab_frame));
}

}  // namespace editor
}  // namespace apoe
