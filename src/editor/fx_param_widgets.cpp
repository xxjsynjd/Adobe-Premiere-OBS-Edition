// 参数控件的统一生成器。类型约定见 fx_plugin.hpp。
#include "fx_param_widgets.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QSpinBox>

namespace apoe {
namespace editor {

QWidget *make_param_form(QWidget *parent, const std::vector<fx::ParamSpec> &specs,
                         std::map<std::string, std::string> *vals,
                         const std::function<void()> &on_changed) {
    auto *host = new QWidget(parent);
    auto *form = new QFormLayout(host);
    form->setContentsMargins(0, 0, 0, 0);
    form->setLabelAlignment(Qt::AlignRight);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    if (specs.empty()) {
        form->addRow(new QLabel(QStringLiteral("（没有参数）"), host));
        return host;
    }

    for (const auto &sp : specs) {
        std::string cur = sp.def;
        if (vals) {
            auto it = vals->find(sp.key);
            if (it != vals->end())
                cur = it->second;
        }
        QString val = QString::fromStdString(cur);
        QString label = QString::fromStdString(sp.label);
        if (!sp.desc.empty())
            label.setToolTip(QString::fromStdString(sp.desc));
        std::string key = sp.key;

        if (sp.type == "bool") {
            auto *w = new QCheckBox(host);
            w->setChecked(val == "1" || val == "true" || val == "True" || val == "yes");
            w->setEnabled(vals != nullptr);
            QObject::connect(w, &QCheckBox::toggled, host, [vals, key, on_changed](bool on) {
                if (vals)
                    (*vals)[key] = on ? "1" : "0";
                if (on_changed)
                    on_changed();
            });
            form->addRow(label, w);
        } else if (sp.type == "enum") {
            auto *w = new QComboBox(host);
            for (auto &o : sp.options)
                w->addItem(QString::fromStdString(o));
            int idx = w->findText(val);
            if (idx >= 0)
                w->setCurrentIndex(idx);
            w->setEnabled(vals != nullptr);
            QObject::connect(w, &QComboBox::currentTextChanged, host,
                             [vals, key, on_changed](const QString &t) {
                                 if (vals)
                                     (*vals)[key] = t.toStdString();
                                 if (on_changed)
                                     on_changed();
                             });
            form->addRow(label, w);
        } else if (sp.type == "int") {
            auto *w = new QSpinBox(host);
            bool bounded = (sp.max > sp.min);
            w->setRange(bounded ? (int)sp.min : -1000000000, bounded ? (int)sp.max : 1000000000);
            if (sp.step > 0)
                w->setSingleStep((int)sp.step);
            w->setValue((int)val.toDouble());
            w->setEnabled(vals != nullptr);
            QObject::connect(w, QOverload<int>::of(&QSpinBox::valueChanged), host,
                             [vals, key, on_changed](int n) {
                                 if (vals)
                                     (*vals)[key] = QString::number(n).toStdString();
                                 if (on_changed)
                                     on_changed();
                             });
            form->addRow(label, w);
        } else if (sp.type == "float") {
            auto *w = new QDoubleSpinBox(host);
            bool bounded = (sp.max > sp.min);
            w->setRange(bounded ? sp.min : -1e9, bounded ? sp.max : 1e9);
            w->setDecimals(3);
            w->setSingleStep(sp.step > 0 ? sp.step : 0.01);
            w->setValue(val.toDouble());
            w->setEnabled(vals != nullptr);
            QObject::connect(w, QOverload<double>::of(&QDoubleSpinBox::valueChanged), host,
                             [vals, key, on_changed](double n) {
                                 if (vals)
                                     (*vals)[key] = QString::number(n, 'g', 6).toStdString();
                                 if (on_changed)
                                     on_changed();
                             });
            form->addRow(label, w);
        } else {
            auto *w = new QLineEdit(val, host);
            w->setEnabled(vals != nullptr);
            QObject::connect(w, &QLineEdit::textEdited, host,
                             [vals, key, on_changed](const QString &t) {
                                 if (vals)
                                     (*vals)[key] = t.toStdString();
                                 if (on_changed)
                                     on_changed();
                             });
            form->addRow(label, w);
        }
    }
    return host;
}

}  // namespace editor
}  // namespace apoe
