#include "themes.h"
#include "roundedwindow.h"

#include <QApplication>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QGridLayout>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUrl>

namespace Themes {
namespace {
struct Theme {
    QString id, title, window, panel, text, border, accent, selected, raised, primary, muted;
    bool dark;
};

const Theme presets[] = {
    {"classic", "经典蓝白", "#f1f5fa", "#ffffff", "#172b42", "#c4d2e3", "#1865b3", "#d7e9fc", "#e9eff7", "#1865b3", "#53677e", false},
    {"Aqua", "Aqua", "#ececec", "#ffffff", "#202124", "#c4c6cb", "#0071ff", "#cbe4ff", "#e3e3e3", "#0068cf", "#5f6470", false},
    {"MaterialDark", "Material Dark", "#1e1d23", "#282830", "#edf2f8", "#51535e", "#04b97f", "#254b46", "#34343e", "#007653", "#b5c3d0", true},
    {"ElegantDark", "Elegant Dark", "#414141", "#2a2a2a", "#fafafa", "#656565", "#bfcfde", "#455364", "#383838", "#52677e", "#c5c5c5", true},
    {"Ubuntu", "Ubuntu", "#f0f0f0", "#fffdfa", "#392f2b", "#c9beb3", "#e56124", "#ffdec7", "#ebe5de", "#b74713", "#706258", false}
};

QString read(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > 1024 * 1024) return {};
    const auto bytes = file.readAll();
    if (file.error() != QFileDevice::NoError || bytes.contains('\0')) return {};
    const auto text = QString::fromUtf8(bytes);
    return text.contains(QChar::ReplacementCharacter) ? QString() : text;
}

bool write(const QString &path, const QString &content)
{
    QSaveFile file(path);
    const auto bytes = content.toUtf8();
    return !bytes.isEmpty() && file.open(QIODevice::WriteOnly)
        && file.write(bytes) == bytes.size() && file.commit();
}

QStringList customFiles(const QString &root)
{
    QStringList names;
    const QDir dir(root);
    const auto entries = dir.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
    for (const auto &entry : entries) {
        if (entry.isDir()) {
            const QFileInfo file(entry.filePath() + "/theme.qss");
            if (file.isFile() && !file.isSymLink()) names << entry.fileName() + "/theme.qss";
        } else if (entry.suffix().compare("qss", Qt::CaseInsensitive) == 0) {
            names << entry.fileName();
        }
    }
    return names;
}

QString customStyle(const QString &path)
{
    QString css = read(path);
    css.remove(QRegularExpression(R"(/\*.*?\*/)", QRegularExpression::DotMatchesEverythingOption));
    if (css.contains("/*") || css.contains("*/")) return {};
    const QRegularExpression property(R"(^[-\w]+$)");
    const QRegularExpression dimension(R"(^-?(\d+(?:\.\d+)?)(?:px|pt|em|ex)$)", QRegularExpression::CaseInsensitiveOption);
    // 先排除不完整规则，避免错误内容连带破坏基础样式。
    const QRegularExpression rule(R"(\G\s*[^{};]+?\s*\{([^{}]*)\})");
    css = css.trimmed();
    for (int pos = 0; pos < css.size();) {
        const auto match = rule.match(css, pos);
        if (!match.hasMatch() || match.captured(0).section('{', 0, 0).trimmed().isEmpty()) return {};
        const auto body = match.captured(1);
        bool declared = false;
        for (const auto &part : body.split(';', QString::SkipEmptyParts)) {
            if (part.trimmed().isEmpty()) continue;
            const int colon = part.indexOf(':');
            const auto key = part.left(colon).trimmed().toLower();
            const auto value = part.mid(colon + 1).trimmed();
            if (colon < 1 || !property.match(key).hasMatch() || value.isEmpty()) return {};
            // 允许嵌套渐变和带括号的图片名，但未闭合的函数或引号不能交给全局样式表。
            QChar quote;
            int depth = 0;
            for (int i = 0; i < value.size(); ++i) {
                const auto ch = value.at(i);
                if (ch == '\\') { ++i; continue; }
                if (!quote.isNull()) {
                    if (ch == quote) quote = QChar();
                } else if (ch == '\'' || ch == '"') quote = ch;
                else if (ch == '(') ++depth;
                else if (ch == ')' && --depth < 0) return {};
            }
            if (depth || !quote.isNull()) return {};
            if ((key == "color" || key == "background-color" || key == "selection-color"
                || key == "selection-background-color") && !value.contains('(') && !QColor::isValidColor(value)) return {};
            if (key.endsWith("width") || key.endsWith("height") || key == "font-size") {
                const auto size = dimension.match(value);
                if (size.hasMatch() && size.captured(1).toDouble() > (key == "font-size" ? 256 : 16384)) return {};
            }
            declared = true;
        }
        if (!declared) return {};
        pos = match.capturedEnd();
    }

    // 图片相对于主题文件定位，拒绝网络地址和越出主题目录的路径。
    const QDir base = QFileInfo(path).absoluteDir();
    const QRegularExpression url(R"css(\burl\s*\(\s*(['"]?)(.*?)\1\s*\))css",
        QRegularExpression::CaseInsensitiveOption | QRegularExpression::DotMatchesEverythingOption);
    QString result;
    int offset = 0;
    auto matches = url.globalMatch(css);
    while (matches.hasNext()) {
        const auto match = matches.next();
        QString name = QDir::fromNativeSeparators(match.captured(2).trimmed());
        if (name.isEmpty() || name.contains('"') || name.contains('\n') || name.contains('\r')) return {};
        if (!name.startsWith(":/")) {
            if (name.contains(':') || name.startsWith('/') || name.split('/').contains("..")) return {};
            const auto file = QFileInfo(base.filePath(name));
            if (!file.isFile() || !file.canonicalFilePath().startsWith(base.canonicalPath() + "/")) return {};
            name = file.absoluteFilePath();
        }
        result += css.mid(offset, match.capturedStart() - offset) + "url(\"" + name + "\")";
        offset = match.capturedEnd();
    }
    return result + css.mid(offset);
}

QString style(const QString &root, const QString &id)
{
    const QString base = read(":/interface.qss");
    if (id == "classic") return base;
    for (const auto &t : presets) {
        if (id != t.id) continue;
        const auto common = read(":/themes/base.qss").arg(t.window, t.panel, t.text, t.border,
                                                       t.accent, t.selected, t.raised, t.primary, t.muted);
        return base + "\n" + read(":/themes/" + id + ".qss") + "\n" + common
            + "\n" + (t.dark ? read(":/themes/dark.qss") : QString());
    }
    if (!customFiles(root).contains(id)) return {};
    const auto css = customStyle(QDir(root).filePath(id));
    return css.isEmpty() ? QString() : base + "\n" + css;
}

void apply(const QString &id, const QString &css)
{
    qApp->setProperty("currentTheme", id);
    if (qApp->styleSheet() != css) qApp->setStyleSheet(css);
}

QIcon swatch(const Theme &theme)
{
    QPixmap image(80, 64);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QColor(theme.border));
    painter.setBrush(QColor(theme.window));
    painter.drawRoundedRect(1, 1, 78, 62, 9, 9);
    painter.fillRect(9, 10, 62, 42, QColor(theme.panel));
    painter.fillRect(15, 17, 32, 5, QColor(theme.text));
    painter.fillRect(15, 28, 50, 4, QColor(theme.muted));
    painter.fillRect(37, 38, 28, 9, QColor(theme.accent));
    painter.end();
    image.setDevicePixelRatio(2);
    return QIcon(image);
}
}

QString directory()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation) + "/themes";
}

void restore(const QString &root, bool reset)
{
    const QString path = QDir(root).filePath("selected.txt");
    const QString id = read(path).trimmed();
    const QString css = reset || id.isEmpty() ? QString() : style(root, id);
    if (!css.isEmpty()) {
        apply(id, css);
    } else {
        apply("classic", style(root, "classic"));
        if (!id.isEmpty()) write(path, "classic");
    }
}

void choose(QWidget *parent, const QString &root, const std::function<void()> &refresh)
{
    RoundedDialog dialog(parent);
    dialog.setWindowTitle("外观与主题");
    dialog.setObjectName("themeDialog");
    auto *layout = new QVBoxLayout(&dialog);
    layout->setSpacing(12);
    auto *heading = new QLabel("内置主题");
    heading->setProperty("role", "sectionTitle");
    layout->addWidget(heading);
    auto *grid = new QGridLayout;
    layout->addLayout(grid);
    auto *tools = new QHBoxLayout;
    layout->addLayout(tools);
    auto *custom = new QLabel("自定义主题");
    custom->setProperty("role", "sectionTitle");
    tools->addWidget(custom);
    tools->addStretch();
    auto *folder = new QPushButton("打开目录");
    auto *reload = new QPushButton("刷新");
    auto *exportButton = new QPushButton("导出默认样式表…");
    for (auto *button : {folder, reload, exportButton}) tools->addWidget(button);
    auto *list = new QComboBox;
    list->setObjectName("customThemes");
    list->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    layout->addWidget(list);
    auto *help = new QLabel("将 UTF-8 的 .qss 文件或含 theme.qss 的文件夹放入目录，刷新后选择。\n"
                            "仅加载可信主题。如遇显示异常，请完全退出后按住 Shift 启动。");
    help->setProperty("role", "muted");
    help->setWordWrap(true);
    layout->addWidget(help);
    auto *status = new QLabel;
    status->setTextFormat(Qt::PlainText);
    status->setWordWrap(true);
    layout->addWidget(status);
    auto *buttons = new QHBoxLayout;
    layout->addLayout(buttons);
    auto *reset = new QPushButton("恢复默认");
    auto *save = new QPushButton("应用");
    save->setObjectName("applyTheme");
    auto *cancel = new QPushButton("取消");
    buttons->addWidget(reset);
    buttons->addStretch();
    buttons->addWidget(save);
    buttons->addWidget(cancel);
    const QString previous = qApp->property("currentTheme").toString().isEmpty()
        ? "classic" : qApp->property("currentTheme").toString();
    const auto original = qApp->styleSheet();
    QString current = previous;
    QMap<QString, QPushButton *> cards;
    auto mark = [&]() {
        for (auto it = cards.begin(); it != cards.end(); ++it) it.value()->setChecked(it.key() == current);
        list->setCurrentIndex(qMax(0, list->findData(current)));
    };
    auto preview = [&](const QString &id) {
        const QString css = style(root, id);
        if (css.isEmpty()) {
            status->setText("已保留原样式。请检查主题的 UTF-8 编码、颜色、尺寸、括号和图片路径。");
        } else {
            current = id;
            apply(id, css);
            refresh();
            status->setText("正在预览 · " + (cards.contains(id) ? cards[id]->text() : id));
        }
        mark();
    };
    for (const auto &t : presets) {
        auto *card = new QPushButton(swatch(t), t.title);
        card->setObjectName("theme_" + t.id);
        card->setProperty("themeCard", true);
        card->setIconSize(QSize(40, 32));
        card->setCheckable(true);
        card->setAutoDefault(false);
        const int index = cards.size();
        grid->addWidget(card, index / 3, index % 3);
        cards.insert(t.id, card);
        QObject::connect(card, &QPushButton::clicked, &dialog, [&, id = t.id]() { preview(id); });
    }
    auto populate = [&]() {
        list->clear();
        list->addItem("选择自定义样式表…");
        for (const auto &file : customFiles(root)) list->addItem(file, file);
        mark();
    };
    populate();
    status->setText("选择主题即可预览，点击「应用」保存。");
    QObject::connect(list, QOverload<int>::of(&QComboBox::activated), &dialog, [&](int index) {
        if (index > 0) preview(list->itemData(index).toString());
        else mark();
    });
    QObject::connect(reload, &QPushButton::clicked, &dialog, [&]() {
        populate();
        if (!cards.contains(current)) {
            if (list->currentIndex() == 0) preview("classic");
            else preview(current);
        }
    });
    QObject::connect(folder, &QPushButton::clicked, &dialog, [&]() {
        if (!QDir().mkpath(root) || !QDesktopServices::openUrl(QUrl::fromLocalFile(root)))
            status->setText("无法打开目录 " + QDir::toNativeSeparators(root));
    });
    QObject::connect(exportButton, &QPushButton::clicked, &dialog, [&]() {
        if (!QDir().mkpath(root)) {
            status->setText("无法创建主题目录。");
            return;
        }
        const auto path = QFileDialog::getSaveFileName(&dialog, "导出默认样式表",
            QDir(root).filePath("我的主题.qss"), "Qt 样式表 (*.qss)");
        if (path.isEmpty()) return;
        status->setText(write(path, style(root, "classic")) ? "已导出默认样式表。" : "无法写入文件。");
        populate();
    });
    QObject::connect(reset, &QPushButton::clicked, &dialog, [&]() { preview("classic"); });
    QObject::connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    QObject::connect(save, &QPushButton::clicked, &dialog, [&]() {
        if (style(root, current) != qApp->styleSheet()) {
            status->setText("主题文件已变化，请刷新并重新预览。");
            return;
        }
        if (!QDir().mkpath(root) || !write(QDir(root).filePath("selected.txt"), current)) {
            status->setText("主题保存失败，请检查目录写入权限。");
            return;
        }
        dialog.accept();
    });
    dialog.resize(610, dialog.sizeHint().height());
    if (dialog.exec() != QDialog::Accepted && (current != previous || qApp->styleSheet() != original)) {
        apply(previous, original);
        refresh();
    }
}
}
