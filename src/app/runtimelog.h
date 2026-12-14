#pragma once
#include <QString>
#include <QJsonObject>

namespace RuntimeLog {
// Read the logging section before ConfigManager emits its own startup diagnostics.
void start(const QString &appData);
bool configure(const QString &directory, bool separateRuns, QString *error = nullptr);
bool applySettings(const QString &directory, const QJsonObject &settings, QString *error = nullptr);
QString overview();
void stop();
}
