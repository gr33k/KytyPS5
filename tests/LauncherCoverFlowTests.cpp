// Exercise the real OpenGL surface with generated swatches and no game files.
#include "coverFlow.h"
#include "gameViews.h"

#include <QApplication>
#include <QKeyEvent>
#include <QSignalSpy>
#include <QTest>

class LauncherCoverFlowTests: public QObject {
	Q_OBJECT
private slots:
	void navigation() {
		QTreeWidget library;
		library.setColumnCount(8);
		CoverFlow flow(&library, nullptr);
		connect(&library, &QTreeWidget::currentItemChanged, &flow, &CoverFlow::Refresh);
		flow.resize(960, 540);
		flow.show();
		QVERIFY(QTest::qWaitForWindowExposed(&flow));
		QVERIFY(flow.isValid());
		for (int i = 0; i < 7; ++i) {
			auto* item = new QTreeWidgetItem(&library, {QStringLiteral("Title %1").arg(i)});
			QPixmap cover(256, 256);
			cover.fill(QColor::fromHsv(i * 45, 255, 255));
			item->setIcon(GAME_NAME_COLUMN, QIcon(cover));
		}
		flow.Refresh();
		QCOMPARE(library.currentIndex().row(), 0);
		auto frame = flow.grabFramebuffer();
		QVERIFY(!frame.isNull());
		const auto center = frame.pixelColor(frame.width() / 2, frame.height() * 42 / 100);
		QVERIFY(center.red() > 220 && center.green() < 30);
		QTest::mouseClick(&flow, Qt::LeftButton, Qt::NoModifier, QPoint(704, 229));
		QCOMPARE(library.currentIndex().row(), 1);
		QWheelEvent wheel(QPointF(480, 225), QPointF(480, 225), {}, QPoint(0, 120),
		                  Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
		QApplication::sendEvent(&flow, &wheel);
		QCOMPARE(library.currentIndex().row(), 0);
		QSignalSpy fullscreen(&flow, &CoverFlow::ToggleFullscreen);
		// The old corner label must no longer intercept clicks.
		QTest::mouseClick(&flow, Qt::LeftButton, Qt::NoModifier, QPoint(900, 28));
		QCOMPARE(fullscreen.count(), 0);
		QTest::mouseClick(&flow, Qt::LeftButton, Qt::NoModifier, QPoint(421, 32));
		QCOMPARE(library.currentIndex().row(), 1);
		QTest::mouseClick(&flow, Qt::LeftButton, Qt::NoModifier, QPoint(326, 32));
		QCOMPARE(library.currentIndex().row(), 0);
		QTest::mouseClick(&flow, Qt::LeftButton, Qt::NoModifier, QPoint(586, 32));
		QCOMPARE(fullscreen.count(), 1);
		QTest::keyClick(&flow, Qt::Key_Left);
		QCOMPARE(library.currentIndex().row(), 6);
		QTest::keyClick(&flow, Qt::Key_Right);
		QCOMPARE(library.currentIndex().row(), 0);
		library.topLevelItem(1)->setHidden(true);
		flow.Refresh();
		QTest::keyClick(&flow, Qt::Key_Right);
		QCOMPARE(library.currentIndex().row(), 2);
		QSignalSpy activated(&flow, &CoverFlow::Activate);
		QTest::keyClick(&flow, Qt::Key_Return);
		QCOMPARE(activated.count(), 1);
		library.clear();
		flow.Refresh();
		QTest::keyClick(&flow, Qt::Key_Return);
		QCOMPARE(activated.count(), 1);
		QVERIFY(!flow.grabFramebuffer().isNull());
	}
};

QTEST_MAIN(LauncherCoverFlowTests)
#include "LauncherCoverFlowTests.moc"
