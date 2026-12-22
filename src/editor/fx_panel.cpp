// 效果插件面板实现。列表 = 扫描结果，勾选 + 上下移 = 链的顺序。
#include "fx_panel.hpp"

#include <QComboBox>
#include <QFileDialog>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QStringList>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cstdlib>

#include "fx/fx_plugin.hpp"
#include "fx/fx_stage.hpp"

namespace apoe {
namespace editor {

namespace fx = apoe::fx;

namespace {

class FxPanel : public QWidget {
public:
    explicit FxPanel(QWidget *parent) : QWidget(parent) { build(); loadSettings(); refresh(); }

private:
    QLineEdit *dir_ = nullptr;
    QTableWidget *tbl_ = nullptr;
    QComboBox *stage_ = nullptr;
    QSpinBox *fps_ = nullptr;
    QLineEdit *params_ = nullptr;
    QLabel *status_ = nullptr;
    std::vector<fx::Plugin> found_;
    std::vector<std::string> saved_plugins_;

    void build() {
        auto *v = new QVBoxLayout(this);
        v->setContentsMargins(8, 8, 8, 8);
        v->setSpacing(6);

        // 目录行
        auto *row = new QHBoxLayout;
        dir_ = new QLineEdit(QString::fromStdString(fx::default_fx_dir()));
        row->addWidget(dir_, 1);
        auto *browse = new QPushButton(QStringLiteral("…"));
        browse->setFixedWidth(28);
        row->addWidget(browse);
        auto *scan = new QPushButton(QStringLiteral("扫描"));
        row->addWidget(scan);
        v->addLayout(row);

        // 列表
        tbl_ = new QTableWidget(0, 4, this);
        tbl_->setHorizontalHeaderLabels({QStringLiteral("插件"), QStringLiteral("版本"),
                                         QStringLiteral("说明"), QStringLiteral("路径")});
        tbl_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
        tbl_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        tbl_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
        tbl_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
        tbl_->verticalHeader()->setVisible(false);
        tbl_->setSelectionBehavior(QAbstractItemView::SelectRows);
        tbl_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        v->addWidget(tbl_, 1);

        // 排序按钮
        auto *ord = new QHBoxLayout;
        auto *up = new QPushButton(QStringLiteral("↑ 上移"));
        auto *down = new QPushButton(QStringLiteral("↓ 下移"));
        ord->addWidget(up);
        ord->addWidget(down);
        ord->addStretch(1);
        v->addLayout(ord);

        // 管线
        auto *box = new QGroupBox(QStringLiteral("管线里使用"));
        auto *g = new QVBoxLayout(box);
        auto *r1 = new QHBoxLayout;
        r1->addWidget(new QLabel(QStringLiteral("阶段")));
        stage_ = new QComboBox;
        stage_->addItems({QStringLiteral("关闭"), QStringLiteral("解码后"),
                          QStringLiteral("渲染时"), QStringLiteral("两者")});
        r1->addWidget(stage_, 1);
        r1->addWidget(new QLabel(QStringLiteral("fps")));
        fps_ = new QSpinBox;
        fps_->setRange(1, 240);
        fps_->setValue(30);
        r1->addWidget(fps_);
        g->addLayout(r1);
        auto *r2 = new QHBoxLayout;
        r2->addWidget(new QLabel(QStringLiteral("参数")));
        params_ = new QLineEdit;
        params_->setPlaceholderText(QStringLiteral("k=v;k=v（以 APOE_PARAM_<k> 传给每个插件）"));
        r2->addWidget(params_, 1);
        g->addLayout(r2);
        auto *r3 = new QHBoxLayout;
        auto *apply = new QPushButton(QStringLiteral("应用并启用"));
        auto *stop = new QPushButton(QStringLiteral("停止"));
        r3->addWidget(apply);
        r3->addWidget(stop);
        r3->addStretch(1);
        g->addLayout(r3);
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

        auto *t = new QTimer(this);
        t->setInterval(700);
        connect(t, &QTimer::timeout, this, [this] { refresh(); });
        t->start();
    }

    void doScan() {
        std::string dir = dir_->text().toStdString();
        found_ = fx::scan_dir(dir, 1200);
        fillTable();
        refresh();
    }

    void fillTable() {
        tbl_->setRowCount((int)found_.size());
        for (int i = 0; i < (int)found_.size(); ++i) {
            const fx::Plugin &p = found_[i];
            auto *name = new QTableWidgetItem(QString::fromStdString(p.name));
            name->setFlags(name->flags() | Qt::ItemIsUserCheckable);
            bool on = std::find(saved_plugins_.begin(), saved_plugins_.end(), p.path) !=
                      saved_plugins_.end();
            name->setCheckState(on ? Qt::Checked : Qt::Unchecked);
            if (!p.error.empty())
                name->setToolTip(QString::fromStdString(p.error));
            tbl_->setItem(i, 0, name);
            tbl_->setItem(i, 1, new QTableWidgetItem(QString::fromStdString(p.version)));
            QString desc = QString::fromStdString(p.desc);
            if (desc.isEmpty())
                desc = QString::fromStdString(p.error);
            tbl_->setItem(i, 2, new QTableWidgetItem(desc));
            tbl_->setItem(i, 3, new QTableWidgetItem(QString::fromStdString(p.path)));
        }
    }

    void moveRow(int d) {
        int r = tbl_->currentRow();
        int t = r + d;
        if (r < 0 || t < 0 || t >= tbl_->rowCount())
            return;
        // 通过交换 found_ 与表格两行的所有单元格实现
        std::swap(found_[r], found_[t]);
        for (int c = 0; c < tbl_->columnCount(); ++c) {
            QTableWidgetItem *a = tbl_->takeItem(r, c);
            QTableWidgetItem *b = tbl_->takeItem(t, c);
            tbl_->setItem(r, c, b);
            tbl_->setItem(t, c, a);
        }
        tbl_->setCurrentCell(t, 0);
    }

    fx::Cfg cfgFromUi() const {
        fx::Cfg c;
        c.dir = dir_->text().toStdString();
        c.stage = fx::stage_from_int(stage_->currentIndex());
        c.fps = fps_->value();
        for (int i = 0; i < tbl_->rowCount(); ++i) {
            QTableWidgetItem *it = tbl_->item(i, 0);
            if (!it || it->checkState() != Qt::Checked)
                continue;
            if (i < (int)found_.size())
                c.plugins.push_back(found_[i].path);
        }
        // 参数：k=v;k=v
        QString ps = params_->text();
        for (const QString &kv : ps.split(';', Qt::SkipEmptyParts)) {
            int eq = kv.indexOf('=');
            if (eq <= 0)
                continue;
            c.params.push_back({kv.left(eq).trimmed().toStdString(),
                                kv.mid(eq + 1).trimmed().toStdString()});
        }
        return c;
    }

    void applyChain() {
        fx::Cfg c = cfgFromUi();
        std::string err, path = fx::default_cfg_path();
        if (!fx::save_cfg(path, c, err))
            status_->setText(QStringLiteral("保存配置失败：") + QString::fromStdString(err));
        if (c.stage == fx::Stage::Off) {
            fx::Runtime::get().shutdown();
            refresh();
            return;
        }
        if (c.plugins.empty()) {
            status_->setText(QStringLiteral("先勾选至少一个插件"));
            return;
        }
        if (!fx::Runtime::get().configure(c, err))
            status_->setText(QStringLiteral("启动失败：") + QString::fromStdString(err));
        refresh();
    }

    void loadSettings() {
        fx::Cfg c;
        std::string err;
        if (!fx::load_cfg(fx::default_cfg_path(), c, err))
            return;
        saved_plugins_ = c.plugins;
        if (!c.dir.empty())
            dir_->setText(QString::fromStdString(c.dir));
        stage_->setCurrentIndex((int)c.stage);
        if (c.fps > 0)
            fps_->setValue(c.fps);
        QStringList kv;
        for (const auto &p : c.params)
            kv << QString::fromStdString(p.first + "=" + p.second);
        params_->setText(kv.join(';'));
        doScan();
    }

    void refresh() {
        auto &rt = fx::Runtime::get();
        auto s = rt.stats();
        auto c = rt.cfg();
        if (c.stage == fx::Stage::Off) {
            status_->setText(QStringLiteral("未启用"));
            return;
        }
        QString chain;
        for (auto &n : s.chain)
            chain += QString::fromStdString(n) + QStringLiteral(" → ");
        if (chain.endsWith(QStringLiteral(" → ")))
            chain.chop(3);
        status_->setText(QStringLiteral("阶段：%1 ｜ 链：%2\n提交 %3 ／ 处理 %4 ／ 取走 %5 ／ 丢 %6 ｜ "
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
                                         QString::fromStdString(s.last_error))));
    }
};

}  // namespace

QWidget *make_fx_panel(QWidget *parent, std::function<bool(QImage &)> grab_frame) {
    (void)grab_frame;
    return new FxPanel(parent);
}

}  // namespace editor
}  // namespace apoe
