#pragma once

#include <QString>
#include <functional>

class QWidget;

namespace Themes {
QString directory();
void restore(const QString &root, bool reset);
void choose(QWidget *parent, const QString &root, const std::function<void()> &refresh);
}
