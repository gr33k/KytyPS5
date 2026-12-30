#include "launchServices.h"
#include <QtCore>
#include <QTest>

class LauncherServicesTests: public QObject {
	Q_OBJECT
private slots:
	void saves() {
		QTemporaryDir test;
		QVERIFY(test.isValid());
		const auto root = test.path();
		const QString title = "PPSA12345";
		const auto primary = Launch::SavePath(root, title);
		const auto guest = root + "/_SaveData/[users]/1100/" + title;
		QVERIFY(Launch::SavePath(root, "../unsafe").isEmpty());
		QVERIFY(!Launch::Backup(root, "../unsafe").isEmpty());
		QVERIFY(!Launch::Restore(root, title, "../unsafe").isEmpty());
		QVERIFY(Launch::Backup(root, title).isEmpty());
		QVERIFY(Launch::Snapshots(root, title).isEmpty());
		const auto write = [](const QString& path, const QByteArray& data) {
			QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath()));
			QFile out(path);
			QVERIFY(out.open(QIODevice::WriteOnly));
			QCOMPARE(out.write(data), data.size());
		};
		const auto read = [](const QString& path) {
			QFile in(path);
			return in.open(QIODevice::ReadOnly) ? in.readAll() : QByteArray{};
		};
		write(primary + "/slot/世界.dat", "old");
		write(guest + "/profile", "guest");
		write(root + "/_SaveData/[users]/1200/PPSA99999/profile", "unrelated");
		QCOMPARE(Launch::SaveFolders(root, title), (QStringList{primary, guest}));
		QVERIFY(Launch::SaveFolders(root, "../unsafe").isEmpty());
		QString snapshot;
		QVERIFY(Launch::Backup(root, title, &snapshot).isEmpty());
		QVERIFY(!snapshot.isEmpty());
		write(primary + "/slot/世界.dat", "new");
		write(guest + "/profile", "other");
		QVERIFY(Launch::Restore(root, title, snapshot).isEmpty());
		QCOMPARE(read(primary + "/slot/世界.dat"), QByteArray("old"));
		QCOMPARE(read(guest + "/profile"), QByteArray("guest"));
		auto backups = Launch::Snapshots(root, title);
		QCOMPARE(backups.size(), 2);
		backups.removeAll(snapshot);
		QVERIFY(Launch::Restore(root, title, backups.first()).isEmpty());
		QCOMPARE(read(primary + "/slot/世界.dat"), QByteArray("new"));
		write(Launch::BackupPath(root, title) + "/" + snapshot + "/main/slot/世界.dat", "corrupt");
		QVERIFY(!Launch::Restore(root, title, snapshot).isEmpty());
		QCOMPARE(read(primary + "/slot/世界.dat"), QByteArray("new"));
		QCOMPARE(read(guest + "/profile"), QByteArray("other"));
	}
	void failures() {
		QVERIFY(Launch::Diagnosis("Graphics pipeline creation failed: result=eErrorUnknown").contains("shader"));
		QVERIFY(Launch::Diagnosis("Graphics pipeline creation failed: result=-13 vs=0xA ps=0xB depth=130").contains("vs=0xA ps=0xB"));
		QVERIFY(Launch::Diagnosis("Compute pipeline creation failed: result=-13 cs=0xC wave=64").contains("cs=0xC"));
		QVERIFY(Launch::Diagnosis("elf is not valid").contains("executable"));
		QVERIFY(Launch::Diagnosis("eErrorDeviceLost").contains("Vulkan"));
		QVERIFY(Launch::Diagnosis("Initialized: Graphics").isEmpty());
	}
};
QTEST_GUILESS_MAIN(LauncherServicesTests)
#include "LauncherServicesTests.moc"
