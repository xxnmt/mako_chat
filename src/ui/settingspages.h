#pragma once

#include <functional>
#include <QString>

class QWidget;
QWidget *buildSettingsPages(QWidget *history, std::function<void()> applied, QWidget *parent,
                            std::function<QString()> overview = {});
