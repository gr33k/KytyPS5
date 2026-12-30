#pragma once

#include <QOpenGLWidget>
#include <QPolygonF>
#include <QSet>
#include <QTimer>
#include <QVariantAnimation>

class ControllerPreview;
class QTreeWidget;
class QTreeWidgetItem;

// The tree owns the games, their order, filtering and selection. Keep only
// row numbers here so a rescan cannot leave dangling game pointers.
class CoverFlow final: public QOpenGLWidget {
	Q_OBJECT
public:
	CoverFlow(QTreeWidget* library, QWidget* parent);
	void Refresh();
	void ShowNavigation();
	void SetController(ControllerPreview* controller);
	void SetDetails(QString base, QString status, QString trophies);

signals:
	void Activate();
	void Context(QTreeWidgetItem* item);
	void ToggleFullscreen();

protected:
	void paintGL() override;
	void keyPressEvent(QKeyEvent*) override;
	void mousePressEvent(QMouseEvent*) override;
	void mouseMoveEvent(QMouseEvent*) override;
	void leaveEvent(QEvent*) override;
	void mouseDoubleClickEvent(QMouseEvent*) override;
	void wheelEvent(QWheelEvent*) override;
	void hideEvent(QHideEvent*) override;

private:
	void Move(int step);
	void Choose(int position);
	void LoadBackdrop(const QString& base);
	int Hit(const QPointF& point) const;
	QTreeWidget* m_tree;
	QList<int> m_rows;
	QList<QPair<QPolygonF, int>> m_hits;
	QVariantAnimation m_slide, m_fade;
	QVariantAnimation m_navigation;
	QTimer m_dismiss;
	enum class Hint { None, Previous, Next, Fullscreen };
	Hint NavigationHit(const QPointF& point) const;
	Hint m_hover = Hint::None;
	QRectF m_previous_button, m_next_button;
	QPixmap m_previous, m_backdrop;
	QColor m_accent{85, 158, 255};
	QString m_base, m_status, m_trophies;
	QSet<QString> m_pressed;
	QRectF m_left, m_right, m_full;
	int m_index = -1;
	int m_wheel = 0;
	qreal m_position = 0;
	qreal m_blend = 1;
};
