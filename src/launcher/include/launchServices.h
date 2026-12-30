#pragma once
#include <QJsonObject>
#include <QJsonArray>
#include <QStringList>

namespace Launch {
QString Runtime();
QString Emulator(const QString& root);
QString Diagnosis(const QString& log);
QJsonArray Devices();
QJsonObject Check(const QString& game, int gpu, const QString& executable = {});
QString SavePath(const QString& root, const QString& title);
QStringList SaveFolders(const QString& root, const QString& title);
QString BackupPath(const QString& root, const QString& title);
QStringList Snapshots(const QString& root, const QString& title);
QString Backup(const QString& root, const QString& title, QString* created = nullptr);
QString Restore(const QString& root, const QString& title, const QString& snapshot);
}
