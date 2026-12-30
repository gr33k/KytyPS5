#pragma once

#include <QSqlDatabase>
#include <QStringList>
#include <QMap>
#include <vector>

struct GameMetadata {
	QString title_name, title_id, gameVersion, firmwareVer;
	bool pro_supported = false, vr_supported = false, activity_intent = false;
	bool operator==(const GameMetadata&) const = default;
};

struct LibraryEntry {
	QString base, game_path, legacy_game_path;
	GameMetadata metadata;
	bool archive = false;
	QString root;
	qint64 stamp = 0;
	bool offline = false;
	bool operator==(const LibraryEntry&) const = default;
};

struct PlayStats {
	qint64 last = 0, milliseconds = 0;
	int launches = 0;
};

// One connection per settings profile, owned by the launcher thread.
class LibraryDatabase {
public:
	LibraryDatabase() = default;
	~LibraryDatabase();
	Q_DISABLE_COPY_MOVE(LibraryDatabase)
	bool Open(const QString& file);
	bool Ready() const { return m_db.isOpen(); }
	std::vector<LibraryEntry> Load(const QStringList& roots);
	bool Save(const std::vector<LibraryEntry>& entries);
	QByteArray Cover(const QString& path, qint64 stamp);
	qint64 Size(const QString& path);
	void SetSize(const QString& path, qint64 bytes);
	void SetCover(const QString& path, qint64 stamp, const QByteArray& data);
	bool Record(const QString& session, const QString& path, qint64 start, qint64 elapsed);
	QMap<QString, PlayStats> History();
private:
	QSqlDatabase m_db;
};
