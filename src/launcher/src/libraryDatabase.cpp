#include "libraryDatabase.h"

#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>
#include <QDebug>

namespace {
bool Execute(QSqlQuery& query) {
	if (query.exec()) return true;
	qWarning() << "Library database:" << query.lastError();
	return false;
}
}

LibraryDatabase::~LibraryDatabase() {
	const auto name = m_db.connectionName();
	m_db = QSqlDatabase();
	if (!name.isEmpty()) QSqlDatabase::removeDatabase(name);
}

bool LibraryDatabase::Open(const QString& file) {
	m_db = QSqlDatabase::addDatabase("QSQLITE", QUuid::createUuid().toString());
	m_db.setDatabaseName(file);
	m_db.setConnectOptions("QSQLITE_BUSY_TIMEOUT=100");
	if (!m_db.open()) {
		qWarning() << m_db.lastError();
		return false;
	}
	QSqlQuery q(m_db);
	if (!q.exec("PRAGMA user_version") || !q.next() || q.value(0).toInt() > 1) {
		m_db.close();
		return false;
	}
	q.finish();
	for (const auto* sql : {
	    "PRAGMA journal_mode=WAL", "PRAGMA synchronous=NORMAL", "BEGIN IMMEDIATE",
	    "CREATE TABLE IF NOT EXISTS games(path TEXT PRIMARY KEY,root TEXT,base TEXT,legacy TEXT,"
	    "name TEXT,serial TEXT,version TEXT,firmware TEXT,pro INTEGER,vr INTEGER,activity INTEGER,"
	    "archive INTEGER,stamp INTEGER,bytes INTEGER,cover BLOB)",
	    "CREATE TABLE IF NOT EXISTS sessions(id TEXT PRIMARY KEY,path TEXT NOT NULL,"
	    "started INTEGER NOT NULL,elapsed INTEGER NOT NULL)",
	    "CREATE INDEX IF NOT EXISTS sessions_path ON sessions(path)",
	    "PRAGMA user_version=1", "COMMIT"}) {
		if (!q.exec(sql)) {
			qWarning() << q.lastError();
			m_db.rollback();
			m_db.close();
			return false;
		}
	}
	return true;
}

std::vector<LibraryEntry> LibraryDatabase::Load(const QStringList& roots) {
	std::vector<LibraryEntry> entries;
	if (!Ready()) return entries;
	QSqlQuery q(m_db);
	if (!q.exec("SELECT base,path,legacy,name,serial,version,firmware,pro,vr,activity,archive,root,stamp "
	            "FROM games ORDER BY rowid")) return entries;
	while (q.next()) {
		if (!roots.contains(q.value(11).toString())) continue;
		entries.push_back({q.value(0).toString(), q.value(1).toString(), q.value(2).toString(),
		    {q.value(3).toString(), q.value(4).toString(), q.value(5).toString(), q.value(6).toString(),
		     q.value(7).toBool(), q.value(8).toBool(), q.value(9).toBool()},
		    q.value(10).toBool(), q.value(11).toString(), q.value(12).toLongLong()});
	}
	return entries;
}

bool LibraryDatabase::Save(const std::vector<LibraryEntry>& entries) {
	if (!Ready() || !m_db.transaction()) return false;
	QSqlQuery q(m_db);
	bool ok = q.exec("CREATE TEMP TABLE IF NOT EXISTS seen(path TEXT PRIMARY KEY)") &&
	          q.exec("DELETE FROM seen");
	QSqlQuery seen(m_db);
	ok = ok && seen.prepare("INSERT OR IGNORE INTO seen VALUES(?)") &&
	     q.prepare("INSERT INTO games(path,root,base,legacy,name,serial,version,firmware,pro,vr,activity,archive,stamp)"
	               " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?) ON CONFLICT(path) DO UPDATE SET root=excluded.root,"
	               "base=excluded.base,legacy=excluded.legacy,name=excluded.name,serial=excluded.serial,"
	               "version=excluded.version,firmware=excluded.firmware,pro=excluded.pro,vr=excluded.vr,"
	               "activity=excluded.activity,archive=excluded.archive,stamp=excluded.stamp,"
	               "cover=CASE WHEN games.stamp=excluded.stamp THEN games.cover END,"
	               "bytes=CASE WHEN games.version=excluded.version THEN games.bytes END");
	for (const auto& e : entries) {
		if (!ok) break;
		seen.bindValue(0, e.game_path);
		ok = Execute(seen);
		if (e.offline) continue;
		const auto& m = e.metadata;
		const QVariantList args{e.game_path, e.root, e.base, e.legacy_game_path, m.title_name,
		                        m.title_id, m.gameVersion, m.firmwareVer, m.pro_supported, m.vr_supported,
		                        m.activity_intent, e.archive, e.stamp};
		for (int i = 0; i < args.size(); ++i) q.bindValue(i, args[i]);
		ok = ok && Execute(q);
	}
	if (ok && q.exec("DELETE FROM games WHERE path NOT IN (SELECT path FROM seen)") && m_db.commit())
		return true;
	m_db.rollback();
	return false;
}

QByteArray LibraryDatabase::Cover(const QString& path, qint64 stamp) {
	if (!Ready()) return {};
	QSqlQuery q(m_db);
	q.prepare("SELECT cover FROM games WHERE path=? AND stamp=?");
	q.addBindValue(path);
	q.addBindValue(stamp);
	return Execute(q) && q.next() ? q.value(0).toByteArray() : QByteArray();
}

qint64 LibraryDatabase::Size(const QString& path) {
	if (!Ready()) return -1;
	QSqlQuery q(m_db);
	q.prepare("SELECT bytes FROM games WHERE path=? AND bytes IS NOT NULL");
	q.addBindValue(path);
	return Execute(q) && q.next() ? q.value(0).toLongLong() : -1;
}

void LibraryDatabase::SetSize(const QString& path, qint64 bytes) {
	if (!Ready() || bytes < 0) return;
	QSqlQuery q(m_db);
	q.prepare("UPDATE games SET bytes=? WHERE path=?");
	q.addBindValue(bytes);
	q.addBindValue(path);
	Execute(q);
}

void LibraryDatabase::SetCover(const QString& path, qint64 stamp, const QByteArray& data) {
	if (!Ready() || data.isEmpty()) return;
	QSqlQuery q(m_db);
	q.prepare("UPDATE games SET cover=? WHERE path=? AND stamp=?");
	q.addBindValue(data);
	q.addBindValue(path);
	q.addBindValue(stamp);
	Execute(q);
}

bool LibraryDatabase::Record(const QString& session, const QString& path, qint64 start, qint64 elapsed) {
	if (!Ready() || session.isEmpty() || path.isEmpty() || elapsed < 0) return false;
	QSqlQuery q(m_db);
	q.prepare("INSERT INTO sessions VALUES(?,?,?,?) ON CONFLICT(id) DO UPDATE SET "
	          "elapsed=max(sessions.elapsed,excluded.elapsed)");
	q.addBindValue(session);
	q.addBindValue(path);
	q.addBindValue(start);
	q.addBindValue(elapsed);
	return Execute(q);
}

QMap<QString, PlayStats> LibraryDatabase::History() {
	QMap<QString, PlayStats> result;
	if (!Ready()) return result;
	QSqlQuery q(m_db);
	if (q.exec("SELECT path,max(started),sum(elapsed),count(*) FROM sessions GROUP BY path")) {
		while (q.next()) result.insert(q.value(0).toString(),
		    {q.value(1).toLongLong(), q.value(2).toLongLong(), q.value(3).toInt()});
	}
	return result;
}
