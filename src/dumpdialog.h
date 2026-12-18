#pragma once

#include "roundedwindow.h"
#include "syncworker.h"
#include <QApplication>
#include <QClipboard>
#include <QDir>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QUrl>
#include <QMimeData>
#include <QPointer>
#include <QPushButton>
#include <QTableWidget>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>
#include <functional>

namespace Dumps {
using Result = SyncWorker::DumpResult;
using File = SyncWorker::DumpFile;

inline QString sizeText(qint64 bytes)
{
    return QLocale().formattedDataSize(bytes, 2);
}

inline QString timeText(const File &file)
{
    return file.modified.toLocalTime().toString("yyyy-MM-dd HH:mm:ss");
}

inline void copy(QObject *context, const QVector<File> &files, bool paths,
                 const std::function<void(bool)> &done, int retries = 4)
{
    if (files.isEmpty()) return;
    auto *clipboard = QApplication::clipboard();
    auto *data = new QMimeData;
    if (paths) {
        QStringList lines;
        for (const auto &file : files) lines.append(file.path);
        data->setText(lines.join('\n'));
    } else {
        QList<QUrl> urls;
        for (const auto &file : files) urls.append(QUrl::fromLocalFile(file.path));
        data->setUrls(urls);
    }
    clipboard->setMimeData(data);
    if (clipboard->ownsClipboard() && clipboard->mimeData() == data) {
        done(true);
        return;
    }
    if (!retries) {
        done(false);
        return;
    }
    // Windows 剪贴板可能被其他进程短暂锁定。等待期间若内容改变，取消重试。
    auto *retry = new QTimer(context);
    retry->setSingleShot(true);
    QObject::connect(clipboard, &QClipboard::dataChanged, retry, [retry, done] {
        retry->stop();
        retry->deleteLater();
        done(false);
    });
    QObject::connect(retry, &QTimer::timeout, retry, [=] {
        QObject::disconnect(clipboard, nullptr, retry, nullptr);
        retry->deleteLater();
        copy(context, files, paths, done, retries - 1);
    });
    retry->start(60);
}

class Monitor final : public QObject
{
    using Callback = std::function<void(const Result &)>;
    struct Request {
        HostEntry host;
        QList<Callback> callbacks;
        int revision;
    };
    struct Cached {
        Result result;
        QElapsedTimer age;
    };
    QHash<QString, Cached> cache;
    QHash<QString, int> revisions;
    QList<Request> pending;
    QSet<QString> running;

    void dispatch()
    {
        // 同一主机串行，慢速共享最多占用两个后台线程。窗口关闭后不等待网络超时。
        while (running.size() < 2) {
            int index = 0;
            while (index < pending.size() && running.contains(pending.at(index).host.id)) ++index;
            if (index == pending.size()) return;
            const auto request = pending.takeAt(index);
            running.insert(request.host.id);
            auto result = std::make_shared<Result>();
            auto *thread = QThread::create([host = request.host, result] {
                *result = SyncWorker::scanDumps(host);
            });
            connect(thread, &QThread::finished, this, [this, request, result] {
                const auto &host = request.host;
                running.remove(host.id);
                if (request.revision != revisions.value(host.id)) {
                    dispatch();
                    return;
                }
                Cached &entry = cache[host.id];
                entry.age.start();
                entry.result = *result;
                updated(host, *result);
                for (const auto &callback : request.callbacks) callback(*result);
                dispatch();
            }, Qt::QueuedConnection);
            connect(thread, &QThread::finished, thread, &QObject::deleteLater);
            thread->start();
        }
    }

public:
    explicit Monitor(QObject *parent) : QObject(parent) {}
    std::function<void(const HostEntry &, const Result &)> updated;

    const Result *cached(const QString &id) const
    {
        const auto it = cache.constFind(id);
        return it == cache.cend() ? nullptr : &it->result;
    }

    void invalidate(const QString &id)
    {
        ++revisions[id];
        cache.remove(id);
        for (int i = pending.size() - 1; i >= 0; --i)
            if (pending.at(i).host.id == id) pending.removeAt(i);
    }

    void scan(const HostEntry &host, bool force, Callback callback = {})
    {
        const auto it = cache.constFind(host.id);
        if (!force && (running.contains(host.id) || (it != cache.cend() && it->age.elapsed() < 60000))) return;
        for (auto &request : pending) {
            if (request.host == host) {
                if (callback) request.callbacks.append(callback);
                return;
            }
        }
        Request request{host, {}, revisions.value(host.id)};
        if (callback) {
            request.callbacks.append(callback);
            pending.prepend(request);
        } else {
            pending.append(request);
        }
        dispatch();
    }
};

class Dialog final : public RoundedDialog
{
    QTableWidget *table;
    QLabel *status;
    QPushButton *refresh;
    Result result;

    void showResult(const Result &value)
    {
        result = value;
        refresh->setEnabled(true);
        status->setText(!value.error.isEmpty() ? value.error : value.files.isEmpty()
            ? QString("此目录没有 Dump 文件") : QString("共 %1 个文件，按修改时间从新到旧排列").arg(value.files.size()));
        table->setRowCount(value.files.size());
        for (int row = 0; row < value.files.size(); ++row) {
            const auto &file = value.files.at(row);
            auto *name = new QTableWidgetItem(QFileInfo(file.path).fileName());
            name->setToolTip(file.path);
            table->setItem(row, 0, name);
            table->setItem(row, 1, new QTableWidgetItem(timeText(file)));
            table->setItem(row, 2, new QTableWidgetItem(sizeText(file.size)));
        }
        if (!value.files.isEmpty()) table->selectRow(0);
    }

    void copySelection(bool paths)
    {
        QVector<File> selected;
        for (int row = 0; row < result.files.size(); ++row)
            if (table->item(row, 0)->isSelected()) selected.append(result.files.at(row));
        if (selected.isEmpty()) return;
        Dumps::copy(this, selected, paths, [this, paths, count = selected.size()](bool ok) {
            if (!ok) status->setText("剪贴板被占用或已变化，请重新复制");
            else status->setText(paths ? QString("已复制 %1 条完整路径").arg(count)
                                       : QString("已复制 %1 个文件，请在目标文件夹中粘贴").arg(count));
        });
    }

public:
    Dialog(QWidget *parent, Monitor *monitor, const HostEntry &host, std::function<void()> open)
        : RoundedDialog(parent)
    {
        setWindowTitle("远程 Dump 文件 · " + host.name);
        resize(740, 420);
        auto *layout = new QVBoxLayout(this);
        auto *path = new QLabel(QDir::toNativeSeparators(host.sharePath));
        path->setTextFormat(Qt::PlainText);
        path->setTextInteractionFlags(Qt::TextSelectableByMouse);
        path->setWordWrap(true);
        layout->addWidget(path);
        table = new QTableWidget(0, 3);
        table->setHorizontalHeaderLabels({"文件名", "修改时间 ↓", "大小"});
        table->verticalHeader()->hide();
        table->setSelectionBehavior(QAbstractItemView::SelectRows);
        table->setSelectionMode(QAbstractItemView::ExtendedSelection);
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
        table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
        layout->addWidget(table);
        status = new QLabel;
        status->setTextFormat(Qt::PlainText);
        status->setWordWrap(true);
        layout->addWidget(status);
        auto *buttons = new QHBoxLayout;
        layout->addLayout(buttons);
        refresh = new QPushButton("刷新");
        auto *folder = new QPushButton("打开所在目录");
        auto *files = new QPushButton("复制文件");
        auto *paths = new QPushButton("复制完整路径");
        buttons->addWidget(refresh);
        buttons->addWidget(folder);
        buttons->addStretch();
        buttons->addWidget(files);
        buttons->addWidget(paths);
        files->setEnabled(false);
        paths->setEnabled(false);
        connect(table, &QTableWidget::itemSelectionChanged, this, [this, files, paths] {
            const bool selected = !table->selectedItems().isEmpty();
            files->setEnabled(selected);
            paths->setEnabled(selected);
        });
        connect(folder, &QPushButton::clicked, this, open);
        connect(files, &QPushButton::clicked, this, [this] { copySelection(false); });
        connect(paths, &QPushButton::clicked, this, [this] { copySelection(true); });
        connect(table, &QTableWidget::cellDoubleClicked, this, [this](int row, int) {
            table->clearSelection();
            table->selectRow(row);
            copySelection(true);
        });
        connect(refresh, &QPushButton::clicked, this, [this, host, monitor] {
            refresh->setEnabled(false);
            table->setRowCount(0);
            status->setText("正在读取远程目录…");
            const QPointer<Dialog> guard(this);
            monitor->scan(host, true, [guard](const Result &value) {
                if (guard) guard->showResult(value);
            });
        });
        refresh->click();
    }
};
}
