#pragma once

#include <memory>

class QDialog;
class QWidget;
class ProcessResourceMonitor;
class NetworkResourceMonitor;

QDialog *createResourceUsageDialog(const std::shared_ptr<ProcessResourceMonitor> &monitor, QWidget *parent,
                                   const std::shared_ptr<NetworkResourceMonitor> &network = {});
