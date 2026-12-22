// 效果插件面板实现。
//
// 数据是"全透传"的：probe 的原始 JSON 原样登在「探测数据」页，
// 参数按 type 自动生成控件（float/int/bool/enum/text），每个插件各存各的值，
// 表格每行还显示该级的实时帧数 / 往返毫秒 —— 跟 PR 的效果控件一个意思。
#include "fx_panel.hpp"

#include <QDrag>
#include <QMimeData>
#include <QPainter>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QDir>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QSplitter>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <map>

#include "fx/fx_plugin.hpp"
#include "fx/fx_stage.hpp"

namespace apoe {
namespace editor {

namespace fx = apoe::fx;

namespace {


// 可拖出的插件表：拖到「效果控件」或时间轴片段上就挂这个效果（PR 式）
class FxTable : public QTableWidget {
public:
    FxTable(int rows, int cols, QWidget *parent = nullptr) : QTableWidget(rows, cols, parent) {
        setDragEnabled(true);
        setDragDropMode(QAbstractItemView::DragOnly);
        setDefaultDropAction(Qt::CopyAction);
    }

protected:
    void startDrag(Qt::DropActions) override {
        int r = currentRow();
        if (r < 0 || !item(r, 4))
            return;
        QVariant v = item(r, 4)->data(Qt::UserRole);
        if (!v.isValid())
            return;
        auto *mime = new QMimeData;
        mime->setData(QStringLiteral("application/x-apoe-fx"), v.toByteArray());
        QString nm = item(r, 0) ? item(r, 0)->text() : QStringLiteral("fx");
        auto *drag = new QDrag(this);
        drag->setMimeData(mime);
        QPixmap pm(160, 26);
        pm.fill(QColor(45, 45, 48));
        QPainter pt(&pm);
        pt.setPen(QColor("#e8e8e8"));
        pt.drawText(pm.rect().adjusted(6, 0, -6, 0), Qt::AlignVCenter | Qt::AlignLeft,
                    pt.fontMetrics().elidedText(nm, Qt::ElideRight, 148));
        pt.end();
        drag->setPixmap(pm);
        drag->setHotSpot(QPoint(8, 13));
        drag->exec(Qt::CopyAction);
    }
};

class FxPanel : public QWidget {
public:
    // 插件表 + 参数表单再高，dock 也能被压到这么小（内容自己在滚动区里）
    QSize minimumSizeHint() const override { return QSize(300, 170); }

    explicit FxPanel(QWidget *parent) : QWidget(parent) {
        build();
        loadSettings();
        refresh();
    }

private:
    QLineEdit *dir_ = nullptr;
    FxTable *tbl_ = nullptr;
    QComboBox *stage_ = nullptr;
    QSpinBox *fps_ = nullptr;
    QLabel *status_ = nullptr;
    QFormLayout *paramForm_ = nullptr;
    QPlainTextEdit *rawJson_ = nullptr;
    QLabel *head_ = nullptr;

    std::vector<fx::PluginInfo> found_;
    std::vector<std::string> order_;  // 勾选的路径，按链顺序
    std::map<std::string, std::map<std::string, std::string>> vals_;  // path -> key -> 值
    int cur_ = -1;
    bool needApply_ = false;

    void build() {
        auto *v = new QVBoxLayout(this);
        v->setContentsMargins(8, 8, 8, 8);
        v->setSpacing(6);

        auto *row = new QHBoxLayout;
        dir_ = new QLineEdit(QString::fromStdString(fx::default_fx_dir()));
        row->addWidget(dir_, 1);
        auto *browse = new QPushButton(QStringLiteral("…"));
        browse->setFixedWidth(28);
        row->addWidget(browse);
        auto *scan = new QPushButton(QStringLiteral("扫描"));
        row->addWidget(scan);
        v->addLayout(row);

        auto *split = new QSplitter(Qt::Vertical, this);

        tbl_ = new FxTable(0, 5, this);
        tbl_->setHorizontalHeaderLabels({QStringLiteral("插件"), QStringLiteral("版本"),
                                         QStringLiteral("说明"), QStringLiteral("运行"),
                                         QStringLiteral("路径")});
        tbl_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
        tbl_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        tbl_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
        tbl_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
        tbl_->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Stretch);
        tbl_->verticalHeader()->setVisible(false);
        tbl_->setSelectionBehavior(QAbstractItemView::SelectRows);
        tbl_->setSelectionMode(QAbstractItemView::SingleSelection);
        tbl_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        split->addWidget(tbl_);

        auto *bottom = new QWidget;
        auto *bv = new QVBoxLayout(bottom);
        bv->setContentsMargins(0, 0, 0, 0);
        bv->setSpacing(4);

        auto *ord = new QHBoxLayout;
        auto *up = new QPushButton(QStringLiteral("↑"));
        auto *down = new QPushButton(QStringLiteral("↓"));
        up->setFixedWidth(28);
        down->setFixedWidth(28);
        ord->addWidget(new QLabel(QStringLiteral("链顺序")));
        ord->addWidget(up);
        ord->addWidget(down);
        ord->addStretch(1);
        bv->addLayout(ord);

        head_ = new QLabel(QStringLiteral("选一行看它的参数"));
        head_->setStyleSheet("color:#dcdcaa");
        bv->addWidget(head_);

        auto *tabs = new QTabWidget;

        auto *scroll = new QScrollArea;
        scroll->setWidgetResizable(true);
        auto *host = new QWidget;
        paramForm_ = new QFormLayout(host);
        paramForm_->setLabelAlignment(Qt::AlignRight);
        paramForm_->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        scroll->setWidget(host);
        tabs->addTab(scroll, QStringLiteral("参数"));

        rawJson_ = new QPlainTextEdit;
        rawJson_->setReadOnly(true);
        rawJson_->setPlaceholderText(QStringLiteral("插件的 --apoe-probe 原始输出（原样透传）"));
        rawJson_->setStyleSheet("font-family:monospace;background:#1e1e1e;color:#c8c8c8");
        tabs->addTab(rawJson_, QStringLiteral("探测数据"));

        bv->addWidget(tabs, 1);
        split->addWidget(bottom);
        split->setStretchFactor(0, 3);
        split->setStretchFactor(1, 4);
        v->addWidget(split, 1);

        auto *box = new QGroupBox(QStringLiteral("管线里使用"));
        auto *g = new QHBoxLayout(box);
        g->addWidget(new QLabel(QStringLiteral("阶段")));
        stage_ = new QComboBox;
        stage_->addItems({QStringLiteral("关闭"), QStringLiteral("解码后"),
                          QStringLiteral("渲染时"), QStringLiteral("两者")});
        g->addWidget(stage_);
        g->addWidget(new QLabel(QStringLiteral("fps")));
        fps_ = new QSpinBox;
        fps_->setRange(1, 240);
        fps_->setValue(30);
        g->addWidget(fps_);
        auto *apply = new QPushButton(QStringLiteral("应用并启用"));
        auto *stop = new QPushButton(QStringLiteral("停止"));
        g->addWidget(apply);
        g->addWidget(stop);
        g->addStretch(1);
        v->addWidget(box);

        status_ = new QLabel(QStringLiteral("未启用"));
        status_->setWordWrap(true);
        status_->setStyleSheet("color:#9cdcfe");
        v->addWidget(status_);

        connect(browse, &QPushButton::clicked, this, [this] {
            QString d = QFileDialog::getExistingDirectory(this, QStringLiteral("选择效果插件目录"),
                                                          dir_->text());
            if (!d.isEmpty()) {
                dir_->setText(d);
                doScan();
            }
        });
        connect(scan, &QPushButton::clicked, this, [this] { doScan(); });
        connect(up, &QPushButton::clicked, this, [this] { moveRow(-1); });
        connect(down, &QPushButton::clicked, this, [this] { moveRow(1); });
        connect(apply, &QPushButton::clicked, this, [this] { applyChain(); });
        connect(stop, &QPushButton::clicked, this, [this] {
            fx::Runtime::get().shutdown();
            refresh();
        });
        connect(tbl_, &QTableWidget::currentCellChanged, this,
                [this](int r, int, int, int) { showParams(r); });
        connect(tbl_, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *it) {
            if (it && it->column() == 0)
                collectOrder();
        });

        auto *t = new QTimer(this);
        t->setInterval(700);
        connect(t, &QTimer::timeout, this, [this] { refresh(); });
        t->start();
    }

    void doScan() {
        // 目录不存在就先建出来：否则表永远是空的，用户会以为"拖不动"
        if (!dir_->text().trimmed().isEmpty())
            QDir().mkpath(dir_->text().trimmed());
        found_ = fx::scan_dir(dir_->text().toStdString(), 1200);
        for (auto &p : found_) {
            auto &m = vals_[p.path];
            for (auto &sp : p.params)
                if (m.find(sp.key) == m.end())
                    m[sp.key] = sp.def;
        }
        fillTable();
        if (cur_ >= (int)found_.size())
            cur_ = -1;
        if (cur_ < 0 && !found_.empty())
            cur_ = 0;
        showParams(cur_);
        refresh();
    }

    void fillTable() {
        tbl_->blockSignals(true);
        tbl_->setRowCount((int)found_.size());
        for (int i = 0; i < (int)found_.size(); ++i) {
            const fx::PluginInfo &p = found_[i];
            auto *name = new QTableWidgetItem(QString::fromStdString(p.name));
            name->setFlags(name->flags() | Qt::ItemIsUserCheckable);
            bool on = std::find(order_.begin(), order_.end(), p.path) != order_.end();
            name->setCheckState(on ? Qt::Checked : Qt::Unchecked);
            if (!p.error.empty())
                name->setToolTip(QString::fromStdString(p.error));
            tbl_->setItem(i, 0, name);
            tbl_->setItem(i, 1, new QTableWidgetItem(QString::fromStdString(p.version)));
            QString desc = QString::fromStdString(p.desc);
            if (desc.isEmpty())
                desc = QString::fromStdString(p.error);
            tbl_->setItem(i, 2, new QTableWidgetItem(desc));
            tbl_->setItem(i, 3, new QTableWidgetItem(QString()));
            auto *pathItem = new QTableWidgetItem(QString::fromStdString(p.path));
            {
                // 拖拽载荷：path / name / param.<key>=<默认值>
                std::string pay = "path=" + p.path + "\nname=" + p.name;
                for (auto &sp : p.params) {
                    const std::string v = vals_.count(p.path) && vals_[p.path].count(sp.key)
                                              ? vals_[p.path][sp.key]
                                              : sp.def;
                    pay += "\nparam." + sp.key + "=" + v;
                }
                pathItem->setData(Qt::UserRole, QByteArray::fromStdString(pay));
            }
            tbl_->setItem(i, 4, pathItem);
        }
        tbl_->blockSignals(false);
    }

    void collectOrder() {
        std::vector<std::string> on;
        for (int i = 0; i < tbl_->rowCount() && i < (int)found_.size(); ++i) {
            QTableWidgetItem *it = tbl_->item(i, 0);
            if (it && it->checkState() == Qt::Checked)
                on.push_back(found_[i].path);
        }
        // 已勾的按原顺序排，新勾的接在后面
        std::vector<std::string> merged;
        for (auto &p : order_)
            if (std::find(on.begin(), on.end(), p) != on.end())
                merged.push_back(p);
        for (auto &p : on)
            if (std::find(merged.begin(), merged.end(), p) == merged.end())
                merged.push_back(p);
        order_ = merged;
    }

    void moveRow(int d) {
        int r = tbl_->currentRow();
        int t = r + d;
        if (r < 0 || t < 0 || t >= tbl_->rowCount())
            return;
        std::swap(found_[r], found_[t]);
        for (int c = 0; c < tbl_->columnCount(); ++c) {
            QTableWidgetItem *a = tbl_->takeItem(r, c);
            QTableWidgetItem *b = tbl_->takeItem(t, c);
            tbl_->setItem(r, c, b);
            tbl_->setItem(t, c, a);
        }
        tbl_->setCurrentCell(t, 0);
    }

    void clearForm() {
        while (paramForm_->rowCount() > 0)
            paramForm_->removeRow(0);
    }

    void showParams(int row) {
        clearForm();
        if (row < 0 || row >= (int)found_.size()) {
            head_->setText(QStringLiteral("选一行看它的参数"));
            rawJson_->setPlainText(QString());
            return;
        }
        const fx::PluginInfo &p = found_[row];
        cur_ = row;
        QString h = QString::fromStdString(p.name);
        if (!p.version.empty())
            h += QStringLiteral("  v%1").arg(QString::fromStdString(p.version));
        if (!p.vendor.empty())
            h += QStringLiteral("  · %1").arg(QString::fromStdString(p.vendor));
        h += QStringLiteral("  · api %1  · %2 个参数").arg(p.api).arg((int)p.params.size());
        head_->setText(h);
        rawJson_->setPlainText(QString::fromStdString(
            p.raw_json.empty() ? (p.error.empty() ? "（这个插件没有 --apoe-probe 输出）" : p.error)
                               : p.raw_json));

        if (p.params.empty()) {
            paramForm_->addRow(new QLabel(QStringLiteral("（这个插件没声明参数）")));
            return;
        }
        auto &m = vals_[p.path];
        for (const auto &sp : p.params) {
            QString val = QString::fromStdString(m.count(sp.key) ? m[sp.key] : sp.def);
            QString label = QString::fromStdString(sp.label);
            const QString descTip = QString::fromStdString(sp.desc);
            (void)descTip;
            QString key = QString::fromStdString(sp.key);
            std::string path = p.path;
            std::string k = sp.key;

            if (sp.type == "bool") {
                auto *w = new QCheckBox;
                w->setChecked(val == "1" || val == "true" || val == "True" || val == "yes");
                connect(w, &QCheckBox::toggled, this, [this, path, k](bool on) {
                    vals_[path][k] = on ? "1" : "0";
                    needApply_ = true;
                });
                paramForm_->addRow(label, w);
            } else if (sp.type == "enum") {
                auto *w = new QComboBox;
                for (auto &o : sp.options)
                    w->addItem(QString::fromStdString(o));
                int idx = w->findText(val);
                if (idx >= 0)
                    w->setCurrentIndex(idx);
                connect(w, &QComboBox::currentTextChanged, this,
                        [this, path, k](const QString &t) {
                            vals_[path][k] = t.toStdString();
                            needApply_ = true;
                        });
                paramForm_->addRow(label, w);
            } else if (sp.type == "int") {
                auto *w = new QSpinBox;
                bool bounded = (sp.max > sp.min);
                w->setRange(bounded ? (int)sp.min : -1000000000, bounded ? (int)sp.max : 1000000000);
                if (sp.step > 0)
                    w->setSingleStep((int)sp.step);
                w->setValue((int)val.toDouble());
                connect(w, QOverload<int>::of(&QSpinBox::valueChanged), this,
                        [this, path, k](int n) {
                            vals_[path][k] = QString::number(n).toStdString();
                            needApply_ = true;
                        });
                paramForm_->addRow(label, w);
            } else if (sp.type == "float") {
                auto *w = new QDoubleSpinBox;
                bool bounded = (sp.max > sp.min);
                w->setRange(bounded ? sp.min : -1e9, bounded ? sp.max : 1e9);
                w->setDecimals(3);
                w->setSingleStep(sp.step > 0 ? sp.step : 0.01);
                w->setValue(val.toDouble());
                connect(w, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
                        [this, path, k](double n) {
                            vals_[path][k] = QString::number(n, 'g', 6).toStdString();
                            needApply_ = true;
                        });
                paramForm_->addRow(label, w);
            } else {
                auto *w = new QLineEdit(val);
                connect(w, &QLineEdit::textEdited, this, [this, path, k](const QString &t) {
                    vals_[path][k] = t.toStdString();
                    needApply_ = true;
                });
                paramForm_->addRow(label, w);
            }
        }
    }

    fx::Cfg cfgFromUi() const {
        fx::Cfg c;
        c.dir = dir_->text().toStdString();
        c.stage = fx::stage_from_int(stage_->currentIndex());
        c.fps = fps_->value();
        for (auto &path : order_) {
            fx::ChainEntry e;
            e.path = path;
            for (auto &p : found_) {
                if (p.path != path)
                    continue;
                for (auto &sp : p.params) {
                    std::string v = sp.def;
                    auto pit = vals_.find(path);
                    if (pit != vals_.end()) {
                        auto kit = pit->second.find(sp.key);
                        if (kit != pit->second.end())
                            v = kit->second;
                    }
                    e.params.push_back({sp.key, v});
                }
            }
            c.chain.push_back(e);
        }
        return c;
    }

    void applyChain() {
        collectOrder();
        fx::Cfg c = cfgFromUi();
        std::string err, path = fx::default_cfg_path();
        if (!fx::save_cfg(path, c, err))
            status_->setText(QStringLiteral("保存配置失败：") + QString::fromStdString(err));
        if (c.stage == fx::Stage::Off) {
            fx::Runtime::get().shutdown();
            refresh();
            return;
        }
        if (c.chain.empty()) {
            status_->setText(QStringLiteral("先勾选至少一个插件"));
            return;
        }
        if (!fx::Runtime::get().configure(c, err))
            status_->setText(QStringLiteral("启动失败：") + QString::fromStdString(err));
        else
            needApply_ = false;
        refresh();
    }

    void loadSettings() {
        fx::Cfg c;
        std::string err;
        if (fx::load_cfg(fx::default_cfg_path(), c, err)) {
            if (!c.dir.empty())
                dir_->setText(QString::fromStdString(c.dir));
            stage_->setCurrentIndex((int)c.stage);
            if (c.fps > 0)
                fps_->setValue(c.fps);
            for (auto &e : c.chain) {
                order_.push_back(e.path);
                for (auto &kv : e.params)
                    vals_[e.path][kv.first] = kv.second;
            }
        }
        doScan();
    }

    void refresh() {
        auto &rt = fx::Runtime::get();
        auto s = rt.stats();
        auto c = rt.cfg();

        tbl_->blockSignals(true);
        for (int i = 0; i < tbl_->rowCount() && i < (int)found_.size(); ++i) {
            QString txt;
            for (auto &ls : s.links) {
                if (ls.path == found_[i].path) {
                    txt = QStringLiteral("%1 帧 / %2 ms（均 %3）")
                              .arg((qulonglong)ls.frames)
                              .arg(ls.last_ms, 0, 'f', 2)
                              .arg(ls.avg_ms, 0, 'f', 2);
                    if (!ls.last_error.empty())
                        txt += QStringLiteral(" ⚠");
                    break;
                }
            }
            QTableWidgetItem *it = tbl_->item(i, 3);
            if (it && it->text() != txt)
                it->setText(txt);
        }
        tbl_->blockSignals(false);

        if (c.stage == fx::Stage::Off) {
            status_->setText(QStringLiteral("未启用（选好插件、把阶段改成解码后/渲染时，再点应用）"));
            return;
        }
        QString chain;
        for (auto &n : s.chain)
            chain += QString::fromStdString(n) + QStringLiteral(" → ");
        if (chain.endsWith(QStringLiteral(" → ")))
            chain.chop(3);
        QString txt = QStringLiteral("阶段：%1 ｜ 链：%2\n提交 %3 ／ 处理 %4 ／ 取走 %5 ／ 丢 %6 ｜ "
                                     "重启 %7 ／ 错误 %8 ｜ 最近 %9 ms ／ 均值 %10 ms%11")
                          .arg(QString::fromUtf8(fx::stage_name(c.stage)))
                          .arg(chain.isEmpty() ? QStringLiteral("(未建)") : chain)
                          .arg((qulonglong)s.submitted)
                          .arg((qulonglong)s.processed)
                          .arg((qulonglong)s.taken)
                          .arg((qulonglong)s.dropped)
                          .arg((qulonglong)s.restarts)
                          .arg((qulonglong)s.errors)
                          .arg(s.last_ms, 0, 'f', 2)
                          .arg(s.avg_ms, 0, 'f', 2)
                          .arg(s.last_error.empty()
                                   ? QString()
                                   : (QStringLiteral("\n错误：") +
                                      QString::fromStdString(s.last_error)));
        if (needApply_)
            txt += QStringLiteral("\n参数改过了，点「应用并启用」才生效");
        status_->setText(txt);
    }
};

}  // namespace

QWidget *make_fx_panel(QWidget *parent, std::function<bool(QImage &)> grab_frame) {
    (void)grab_frame;
    return new FxPanel(parent);
}

}  // namespace editor
}  // namespace apoe
