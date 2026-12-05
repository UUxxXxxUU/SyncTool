#pragma once

#include <memory>

class QDialog;
class QWidget;
class ProcessResourceMonitor;

QDialog *createResourceUsageDialog(const std::shared_ptr<ProcessResourceMonitor> &monitor, QWidget *parent);
