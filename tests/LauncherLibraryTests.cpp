#include "libraryDatabase.h"
#include <QTemporaryDir>
#include <QTest>

class LauncherLibraryTests: public QObject {
	Q_OBJECT
private slots:
	void persistence() {
		QTemporaryDir dir;
		QVERIFY(dir.isValid());
		const auto file = dir.filePath("library.sqlite");
		LibraryEntry game{"G:/Game", "G:/Game", "Game", {"Title", "PPSA001", "1", "2", true, false, true},
		                  false, "G:/", 123};
		{
			LibraryDatabase db;
			QVERIFY(db.Open(file));
			QVERIFY(db.Save({game}));
			db.SetCover(game.game_path, 123, "cover");
			db.SetSize(game.game_path, 580705159276LL);
			QVERIFY(db.Record("one", game.game_path, 100, 30000));
			QVERIFY(db.Record("one", game.game_path, 100, 45000));
			QVERIFY(db.Record("one", game.game_path, 100, 0));
			QVERIFY(db.Record("two", game.game_path, 200, 5000));
		}
		LibraryDatabase db;
		QVERIFY(db.Open(file));
		QVERIFY(db.Load({"Z:/"}).empty());
		QVERIFY(db.Load({"G:/"}) == std::vector<LibraryEntry>{game});
		QCOMPARE(db.Size(game.game_path), 580705159276LL);
		QCOMPARE(db.Cover(game.game_path, 123), QByteArray("cover"));
		game.offline = true;
		QVERIFY(db.Save({game}));
		QCOMPARE(db.Cover(game.game_path, 123), QByteArray("cover"));
		game.offline = false;
		game.stamp++;
		game.metadata.gameVersion = "2";
		QVERIFY(db.Save({game}));
		QVERIFY(db.Cover(game.game_path, 124).isEmpty());
		QCOMPARE(db.Size(game.game_path), -1);
		QVERIFY(db.Save({}));
		QVERIFY(db.Load({"G:/"}).empty());
		const auto stats = db.History().value(game.game_path);
		QCOMPARE(stats.launches, 2);
		QCOMPARE(stats.last, 200);
		QCOMPARE(stats.milliseconds, 50000);
	}
};

QTEST_GUILESS_MAIN(LauncherLibraryTests)
#include "LauncherLibraryTests.moc"
