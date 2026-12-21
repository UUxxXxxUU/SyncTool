#pragma once

#include <QtGlobal>
#include <memory>

class QDialog;
class QTime;
class QWidget;
class ProcessResourceMonitor;
class NetworkResourceMonitor;

QDialog *createResourceUsageDialog(const std::shared_ptr<ProcessResourceMonitor> &monitor, QWidget *parent,
                                   const std::shared_ptr<NetworkResourceMonitor> &network = {});
bool appendResourceDialogSampleForTest(QDialog *dialog, qint64 timeMs, double sendBytesPerSecond,
                                       const QTime &clockTime);
