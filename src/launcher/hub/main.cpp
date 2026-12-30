#include "launchServices.h"
#include "libraryDatabase.h"
#include <QtCore>
#include <cstdio>

namespace {
QString requestId;
void Send(const QString& event, QJsonObject data = {}) {
	data["v"] = 1;
	data["id"] = requestId;
	data["event"] = event;
	const auto bytes = QJsonDocument(data).toJson(QJsonDocument::Compact);
	std::fwrite(bytes.constData(), 1, bytes.size(), stdout);
	std::putchar('\n');
	std::fflush(stdout);
}
int Fail(const QString& message) {
	Send("error", {{"message", message}, {"ok", false}});
	return 2;
}

bool Track(const QString& root, const QString& game, const QJsonObject& request, QJsonObject& report) {
	const auto key = game + "|" + QString::number(request["gpu"].toInt(-1)) +
	                 "|" + QString::number(request["seconds"].toInt(30)) +
	                 "|" + QString::number(request["shaderValidation"].toBool()) +
	                 "|" + QString::number(request["fullscreen"].toBool());
	report["emulatorModified"] = QFileInfo(Launch::Emulator(root)).lastModified().toUTC().toString(Qt::ISODate);
	if (!QDir().mkpath(root + "/_BootTests")) return false;
	const auto path = root + "/_BootTests/history.jsonl";
	QFile history(path);
	if (!history.open(QIODevice::ReadWrite | QIODevice::Append)) return false;
	history.seek(0);
	QJsonObject previous;
	while (!history.atEnd()) {
		auto entry = QJsonDocument::fromJson(history.readLine()).object();
		if (entry["key"].toString() == key) previous = entry;
	}
	report["key"] = key;
	report["previous"] = previous["outcome"];
	report["regression"] = previous["ok"].toBool() && !report["ok"].toBool();
	report["utc"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
	const auto bytes = QJsonDocument(report).toJson(QJsonDocument::Compact) + '\n';
	return history.write(bytes) == bytes.size() && history.flush();
}

int Run(const QJsonObject& request, const QJsonObject& check, const QString& game, bool test) {
	const auto root = Launch::Runtime();
	const auto title = check["title"].toString();
	const auto session = QUuid::createUuid().toString(QUuid::Id128);
	const int seconds = request["seconds"].toInt(30);
	const int gpu = request["gpu"].toInt(-1);
	if (test && (seconds < 1 || seconds > 600)) return Fail("seconds must be between 1 and 600");
	const auto logs = root + (test ? "/_BootTests" : "/_Logs");
	if (!QDir().mkpath(logs)) return Fail("Cannot create log directory");
	const auto logPath = logs + "/" + title + "-" + session + ".log";
	QTemporaryDir sandbox(test ? logs + "/run-XXXXXX" : QDir::tempPath() + "/kyty-XXXXXX");
	if (test && !sandbox.isValid()) return Fail("Cannot create isolated boot directory");
	if (!test) {
		const auto error = Launch::Backup(root, check["saveTitle"].toString());
		if (!error.isEmpty()) return Fail(error);
	}
	QStringList args{"--game", game};
	if (gpu >= 0) args << "--gpu" << QString::number(gpu);
	if (request["fullscreen"].toBool()) args << "--fullscreen";
	if (request["shaderValidation"].toBool()) args << "--shader-validation";
	QProcess process;
	process.setWorkingDirectory(test ? sandbox.path() : root);
	process.setProcessChannelMode(QProcess::MergedChannels);
	process.setStandardOutputFile(logPath);
	process.setStandardInputFile(QProcess::nullDevice());
	process.start(Launch::Emulator(root), args);
	if (!process.waitForStarted(10000)) return Fail(process.errorString());
	const auto started = QDateTime::currentMSecsSinceEpoch();
	QElapsedTimer elapsed;
	elapsed.start();
	LibraryDatabase db;
	if (!test && !db.Open(QCoreApplication::applicationDirPath() + "/KytyLibrary.sqlite"))
		Send("warning", {{"message","Play history unavailable"}});
	Send("started", {{"title", title}, {"saveTitle", check["saveTitle"]}, {"session", session}, {"pid", process.processId()}, {"log", logPath}});
	QFile log(logPath);
	QByteArray tail;
	bool graphics = false, presented = false, guestFlip = false, timedOut = false, depthFallback = false;
	int retries = 0;
	const auto read = [&] {
		if (!log.isOpen() && !log.open(QIODevice::ReadOnly)) return;
		while (true) {
			const auto bytes = log.read(65536);
			if (bytes.isEmpty()) break;
			const QByteArray retry("pipeline retry (uncached");
			retries += (tail.right(retry.size() - 1) + bytes).count(retry);
			tail = tail.right(65536) + bytes;
			graphics |= tail.contains("Initialized: Graphics");
			presented |= tail.contains("KYTY_FIRST_PRESENT");
			guestFlip |= tail.contains("KYTY_GUEST_FLIP");
			depthFallback |= tail.contains("adopting the pipeline without depth");
		}
	};
	qint64 nextCheckpoint = 30000;
	while (process.state() != QProcess::NotRunning && !process.waitForFinished(1000)) {
		read();
		const auto ms = elapsed.elapsed();
		Send("progress", {{"session", session}, {"elapsedMs", ms}, {"graphics", graphics}, {"presented", presented}, {"guestFlip", guestFlip}});
		if (test && ms >= seconds * 1000LL) {
			timedOut = true;
			process.kill();
			process.waitForFinished(-1);
			break;
		}
		if (!test && ms >= nextCheckpoint) {
			db.Record(session, game, started, ms);
			nextCheckpoint += 30000;
		}
	}
	read();
	const auto ms = elapsed.elapsed();
	const bool clean = process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
	const bool failed = !timedOut && !clean;
	if (!test && (clean || ms >= 30000)) db.Record(session, game, started, ms);
	const bool ok = test ? presented && guestFlip && !failed : clean;
	const auto outcome = failed ? "failed" : !test ? "exited" : ok ? "presented" : "no-game-frame";
	QJsonObject report{{"session", session}, {"title", title}, {"ok", ok}, {"outcome", outcome},
	    {"elapsedMs", ms}, {"exitCode", process.exitCode()}, {"boundedStop", timedOut},
	    {"graphics", graphics}, {"presented", presented}, {"guestFlip", guestFlip}, {"depthFallback", depthFallback},
	    {"pipelineRetries", retries}, {"log", logPath}, {"advice", failed ? Launch::Diagnosis(QString::fromUtf8(tail)) : QString()}};
	if (test) {
		if (!failed && !ok) report["advice"] = "No game frame observed. Increase the time limit and check the log for startup errors.";
		if (!Track(root, game, request, report)) return Fail("Could not save boot history");
	}
	Send("finished", report);
	return ok ? 0 : 3;
}
}

int main(int argc, char** argv) {
	QCoreApplication app(argc, argv);
	QFile input;
	if (argc == 1) {
		if (!input.open(stdin, QIODevice::ReadOnly)) return Fail("Cannot read stdin");
	} else {
		input.setFileName(app.arguments().at(1));
		if (!input.open(QIODevice::ReadOnly)) return Fail("Cannot open JSON request");
	}
	const auto request = QJsonDocument::fromJson(argc == 1 ? input.readLine(65537) : input.read(65537)).object();
	requestId = request["id"].toString();
	if (request["v"].toInt() != 1) return Fail("Expected a version 1 JSON request");
	const auto cmd = request["command"].toString();
	const auto root = Launch::Runtime();
	if (cmd == "capabilities") {
		Send("capabilities", {{"commands", QJsonArray{"capabilities","library","check","launch","boot","saves","backup","restore"}},
		                      {"devices", Launch::Devices()}, {"runtime", root}});
		return 0;
	}
	if (cmd == "library") {
		const auto path = app.applicationDirPath();
		LibraryDatabase db;
		if (!db.Open(path + "/KytyLibrary.sqlite")) return Fail("Cannot read library database");
		QSettings settings(path + "/Kyty.ini", QSettings::IniFormat);
		QJsonArray games;
		const auto history = db.History();
		for (const auto& e : db.Load(settings.value("Launcher/game_dirs").toStringList())) {
			const auto stats = history.value(e.game_path);
			games.append(QJsonObject{{"game", e.base}, {"title", e.metadata.title_id}, {"name", e.metadata.title_name},
			    {"version", e.metadata.gameVersion}, {"lastPlayedMs", stats.last}, {"playtimeMs", stats.milliseconds}});
		}
		Send("library", {{"games", games}});
		return 0;
	}
	QLockFile lock(root + "/.kyty-session.lock");
	if (cmd != "check" && !lock.tryLock()) return Fail("A session or save operation is already active");
	if (cmd == "saves" || cmd == "backup" || cmd == "restore") {
		const auto title = request["title"].toString();
		if (Launch::SavePath(root, title).isEmpty()) return Fail("Invalid title");
		QString error, created;
		if (cmd == "backup") error = Launch::Backup(root, title, &created);
		if (cmd == "restore") {
			if (!request["confirm"].toBool()) return Fail("Restore requires confirm:true");
			error = Launch::Restore(root, title, request["snapshot"].toString());
		}
		if (!error.isEmpty()) return Fail(error);
		Send("saves", {{"path", Launch::SavePath(root, title)}, {"created", created},
		               {"folders", QJsonArray::fromStringList(Launch::SaveFolders(root, title))},
		               {"snapshots", QJsonArray::fromStringList(Launch::Snapshots(root, title))}});
		return 0;
	}
	if (cmd != "launch" && cmd != "check" && cmd != "boot") return Fail("Unknown command");
	for (const auto& key : {"fullscreen", "shaderValidation"}) {
		if (request.contains(key) && !request[key].isBool()) return Fail(QString(key) + " must be boolean");
	}
	if (request.contains("gpu") && request["gpu"].toInt(-2) < -1) return Fail("Expected gpu index or -1");
	if (cmd == "boot" && (request["seconds"].toInt(30) > 600 ||
	    (request.contains("seconds") && request["seconds"].toInt(0) <= 0)))
		return Fail("seconds must be between 1 and 600");
	auto path = request["game"].toString();
	const auto wanted = request["title"].toString();
	if (!request.contains("game") && !wanted.isEmpty()) {
		const auto dir = app.applicationDirPath();
		LibraryDatabase db;
		if (!db.Open(dir + "/KytyLibrary.sqlite")) return Fail("Cannot read library database");
		QSettings settings(dir + "/Kyty.ini", QSettings::IniFormat);
		for (const auto& e : db.Load(settings.value("Launcher/game_dirs").toStringList())) {
			if (e.metadata.title_id != wanted) continue;
			if (!path.isEmpty()) return Fail("Ambiguous title; supply an absolute game path");
			path = e.base;
		}
		if (path.isEmpty()) return Fail("Title unavailable; refresh the portable library");
	}
	if (!QDir::isAbsolutePath(path)) return Fail("game must be an absolute directory or archive path");
	const auto game = QDir::cleanPath(QDir::fromNativeSeparators(path));
	auto report = Launch::Check(game, request["gpu"].toInt(-1));
	if (!wanted.isEmpty() && report["ok"].toBool() && report["title"].toString() != wanted) {
		report["ok"] = false;
		report["errors"] = QJsonArray{"Game metadata changed. Refresh the library and verify the title."};
	}
	if (cmd == "boot" && !report["ok"].toBool()) {
		report["outcome"] = "preflight-failed";
		report["advice"] = report["errors"].toVariant().toStringList().join("\n");
		if (!Track(root, game, request, report)) return Fail("Could not save boot history");
	}
	Send("check", report);
	if (!report["ok"].toBool()) return 2;
	if (cmd == "check") return 0;
	return Run(request, report, game, cmd == "boot");
}
