#include "launchServices.h"
#include <QtCore>

namespace Launch {
namespace {
bool Valid(const QString& title) {
	static const QRegularExpression pattern("\\A(?:[A-Za-z]{4}[0-9]{5}|UNKNOWN)\\z");
	return pattern.match(title).hasMatch();
}

bool Linked(const QString& path) {
	const QFileInfo file(path);
	return file.isSymLink() || file.isJunction();
}

bool Safe(const QString& root, const QString& title) {
	return Valid(title) && !root.isEmpty() && !Linked(root + "/_SaveData") &&
	       !Linked(root + "/_SaveBackups") && !Linked(BackupPath(root, title)) &&
	       !Linked(SavePath(root, title)) && !Linked(root + "/_SaveData/[users]");
}

// Use a manifest derived from enumerated paths, never paths supplied by JSON.
bool Visit(const QString& src, const QString& dst, QJsonObject& files, const QString& prefix = {}) {
	if (Linked(src) || !QFileInfo(src).isDir() || !QDir(src).isReadable()) return false;
	if (!dst.isEmpty() && !QDir().mkpath(dst)) return false;
	const auto entries = QDir(src).entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
	for (const auto& item : entries) {
		if (Linked(item.filePath())) return false;
		const auto relative = prefix + item.fileName();
		const auto target = dst.isEmpty() ? QString() : dst + "/" + item.fileName();
		if (item.isDir()) {
			files[relative + "/"] = "dir";
			if (!Visit(item.filePath(), target, files, relative + "/")) return false;
		} else {
			if (!item.isFile() || (!target.isEmpty() && !QFile::copy(item.filePath(), target))) return false;
			QFile in(item.filePath());
			QCryptographicHash hash(QCryptographicHash::Sha256);
			if (!in.open(QIODevice::ReadOnly) || !hash.addData(&in) || in.error() != QFile::NoError) return false;
			files[relative] = QString::fromLatin1(hash.result().toHex());
		}
	}
	return true;
}

QString Slot(const QString& root, const QString& title, const QString& user) {
	if (user == "main") return SavePath(root, title);
	if (!QRegularExpression("\\A-?[0-9]{1,10}\\z").match(user).hasMatch()) return {};
	const auto dir = root + "/_SaveData/[users]/" + user;
	if (Linked(dir) || Linked(dir + "/" + title)) return {};
	return dir + "/" + title;
}
}

QString SavePath(const QString& root, const QString& title) {
	return Valid(title) ? root + "/_SaveData/" + title : QString();
}
QString BackupPath(const QString& root, const QString& title) {
	return Valid(title) ? root + "/_SaveBackups/" + title : QString();
}
QStringList SaveFolders(const QString& root, const QString& title) {
	if (!Safe(root, title)) return {};
	QStringList folders;
	const auto main = SavePath(root, title);
	if (QFileInfo(main).isDir()) folders << main;
	QDir users(root + "/_SaveData/[users]");
	for (const auto& user : users.entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot)) {
		if (user == "main") continue;
		const auto path = Slot(root, title, user);
		if (!path.isEmpty() && QFileInfo(path).isDir()) folders << path;
	}
	return folders;
}
QStringList Snapshots(const QString& root, const QString& title) {
	QStringList result;
	if (!Safe(root, title)) return result;
	QDir dir(BackupPath(root, title));
	for (const auto& name : dir.entryList({"20*"}, QDir::Dirs | QDir::NoSymLinks, QDir::Name | QDir::Reversed)) {
		if (!Linked(dir.filePath(name)) && QFileInfo::exists(dir.filePath(name + "/manifest.json"))) result << name;
	}
	return result;
}

QString Backup(const QString& root, const QString& title, QString* created) {
	if (created) created->clear();
	if (!Safe(root, title)) return "Unsafe save location or invalid title ID.";
	const auto users = root + "/_SaveData/[users]";
	QStringList slotsToCopy{"main"};
	for (const auto& user : QDir(users).entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot)) {
		if (user != "main") slotsToCopy << user;
	}
	QMap<QString, QString> paths;
	for (const auto& user : slotsToCopy) {
		const auto path = Slot(root, title, user);
		if (path.isEmpty()) return "Unexpected guest save directory. Check _SaveData/[users].";
		if (QFileInfo::exists(path)) paths.insert(user, path);
	}
	if (paths.isEmpty()) return {};
	const auto base = BackupPath(root, title);
	if (!QDir().mkpath(base)) return "Cannot create save backup directory.";
	QTemporaryDir stage(base + "/.backup-XXXXXX");
	if (!stage.isValid()) return "Cannot stage save backup.";
	QJsonObject manifest;
	for (auto it = paths.cbegin(); it != paths.cend(); ++it) {
		QJsonObject source, copy;
		const auto dst = stage.filePath(it.key());
		if (!Visit(it.value(), dst, source) || !Visit(dst, {}, copy) || copy != source)
			return "Save backup verification failed. Check free space, links and permissions.";
		manifest[it.key()] = source;
	}
	QSaveFile out(stage.filePath("manifest.json"));
	const auto data = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
	if (!out.open(QIODevice::WriteOnly) || out.write(data) != data.size() || !out.commit())
		return "Could not write save manifest.";
	const auto id = QDateTime::currentDateTimeUtc().toString("yyyy-MM-dd_HH-mm-ss-zzz") + "_" +
	                QUuid::createUuid().toString(QUuid::Id128).left(8);
	if (!QDir().rename(stage.path(), base + "/" + id)) return "Could not finalize save backup.";
	stage.setAutoRemove(false);
	if (created) *created = id;
	return {};
}

QString Restore(const QString& root, const QString& title, const QString& snapshot) {
	if (!Snapshots(root, title).contains(snapshot)) return "Unknown save snapshot.";
	const auto src = BackupPath(root, title) + "/" + snapshot;
	QFile file(src + "/manifest.json");
	if (Linked(file.fileName()) || !file.open(QIODevice::ReadOnly)) return "Cannot read save manifest.";
	const auto manifest = QJsonDocument::fromJson(file.readAll()).object();
	if (manifest.isEmpty()) return "Invalid save manifest.";
	QTemporaryDir stage(root + "/.restore-XXXXXX");
	if (!stage.isValid()) return "Cannot create restore staging directory.";
	QMap<QString, QString> paths;
	for (auto it = manifest.begin(); it != manifest.end(); ++it) {
		const auto path = Slot(root, title, it.key());
		const auto dst = stage.filePath("new-" + it.key());
		QJsonObject original, copy;
		if (path.isEmpty() || !it.value().isObject() || !Visit(src + "/" + it.key(), dst, original) ||
		    original != it.value().toObject() || !Visit(dst, {}, copy) || copy != original)
			return "Snapshot verification failed. Current saves were not changed.";
		paths.insert(it.key(), path);
	}
	const auto error = Backup(root, title);
	if (!error.isEmpty()) return error;
	QStringList moved, installed;
	QDir dir;
	for (auto it = paths.cbegin(); it != paths.cend(); ++it) {
		const auto key = it.key();
		bool ok = dir.mkpath(QFileInfo(it.value()).absolutePath());
		if (ok && QFileInfo::exists(it.value())) {
			ok = dir.rename(it.value(), stage.filePath("old-" + key));
			if (ok) moved << key;
		}
		if (ok && dir.rename(stage.filePath("new-" + key), it.value())) {
			installed << key;
			continue;
		}
		bool recovered = true;
		for (const auto& k : installed) recovered &= dir.rename(paths[k], stage.filePath("new-" + k));
		for (const auto& k : moved) recovered &= dir.rename(stage.filePath("old-" + k), paths[k]);
		if (!recovered) {
			stage.setAutoRemove(false);
			return "Rollback incomplete. Recovery files: " + stage.path();
		}
		return "Restore failed. Previous saves retained.";
	}
	return {};
}
}
