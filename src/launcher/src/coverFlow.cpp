#include "coverFlow.h"
#include "controllerPreview.h"
#include "gameContent.h"
#include "gameViews.h"

#include <QApplication>
#include <QFutureWatcher>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainterPath>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>

CoverFlow::CoverFlow(QTreeWidget* library, QWidget* parent)
    : QOpenGLWidget(parent), m_tree(library) {
	setObjectName(QStringLiteral("cover_flow"));
	setAccessibleName(tr("Cover Flow"));
	setFocusPolicy(Qt::StrongFocus);
	setMouseTracking(true);
	m_navigation.setDuration(280);
	m_navigation.setStartValue(0.);
	m_navigation.setEndValue(1.);
	m_navigation.setEasingCurve(QEasingCurve::InOutSine);
	connect(&m_navigation, &QVariantAnimation::valueChanged, this, [this]() { update(); });
	m_dismiss.setSingleShot(true);
	m_dismiss.setInterval(3200);
	connect(&m_dismiss, &QTimer::timeout, this, [this]() {
		if (!window()->isFullScreen() || m_hover != Hint::None) return;
		m_navigation.setDirection(QAbstractAnimation::Backward);
		m_navigation.start();
	});
	m_slide.setEasingCurve(QEasingCurve::OutCubic);
	m_fade.setDuration(390);
	m_fade.setStartValue(0.);
	m_fade.setEndValue(1.);
	m_fade.setEasingCurve(QEasingCurve::InOutSine);
	connect(&m_slide, &QVariantAnimation::valueChanged, this, [this](const QVariant& v) {
		m_position = v.toReal();
		update();
	});
	connect(&m_fade, &QVariantAnimation::valueChanged, this, [this](const QVariant& v) {
		m_blend = v.toReal();
		update();
	});
	connect(&m_fade, &QVariantAnimation::finished, this, [this]() { m_previous = QPixmap(); });
	connect(library->model(), &QAbstractItemModel::dataChanged, this, [this]() {
		if (isVisible()) update();
	});
}

void CoverFlow::SetController(ControllerPreview* controller) {
	connect(controller, &ControllerPreview::StateChanged, this, [this, controller]() {
		auto held = controller->Pressed();
		if (controller->LeftStick().x() < -0.55) held.insert("Left");
		if (controller->LeftStick().x() > 0.55) held.insert("Right");
		const auto down = held - m_pressed;
		m_pressed = held;
		if (!isVisible() || !window()->isActiveWindow() || QApplication::activeModalWidget() ||
		    QApplication::activePopupWidget() || qobject_cast<QLineEdit*>(QApplication::focusWidget())) return;
		if (down.contains("Left") || down.contains("L1")) Move(-1);
		else if (down.contains("Right") || down.contains("R1")) Move(1);
		else if (down.contains("Cross") && m_index >= 0) emit Activate();
		else if (down.contains("Options") || (down.contains("Circle") && window()->isFullScreen()))
			emit ToggleFullscreen();
	});
}

void CoverFlow::Refresh() {
	QList<int> rows;
	for (int i = 0; i < m_tree->topLevelItemCount(); ++i) {
		if (!m_tree->topLevelItem(i)->isHidden()) rows.append(i);
	}
	const bool changed = rows != m_rows;
	m_rows = std::move(rows);
	m_hits.clear();
	const int next = m_rows.indexOf(m_tree->currentIndex().row());
	if (next < 0 && !m_rows.isEmpty()) {
		Choose(0);
		return;
	}
	if (changed || next != m_index) {
		m_slide.stop();
		if (!changed && m_rows.size() >= 5 && m_index >= 0 && next >= 0) {
			if (next - m_position > m_rows.size() / 2.) m_position += m_rows.size();
			if (m_position - next > m_rows.size() / 2.) m_position -= m_rows.size();
		}
		if (changed || m_index < 0 || next < 0 || std::abs(next - m_position) > 4) {
			m_position = next;
		} else {
			m_slide.setStartValue(m_position);
			m_slide.setEndValue(qreal(next));
			m_slide.setDuration(310);
			m_slide.start();
		}
		m_index = next;
	}
	const auto* item = m_tree->currentItem();
	setAccessibleDescription(item ? item->text(GAME_NAME_COLUMN) : tr("No games"));
	if (next < 0) LoadBackdrop({});
	update();
}

void CoverFlow::SetDetails(QString base, QString status, QString trophies) {
	LoadBackdrop(base);
	m_status = std::move(status);
	m_trophies = std::move(trophies);
	update();
}

void CoverFlow::LoadBackdrop(const QString& base) {
	if (base == m_base) return;
	m_base = base;
	if (base.isEmpty()) {
		m_fade.stop();
		m_previous = m_backdrop = QPixmap();
		return;
	}
	QTimer::singleShot(100, this, [this, base]() {
		if (m_base != base) return;
		auto* watcher = new QFutureWatcher<QImage>(this);
		connect(watcher, &QFutureWatcher<QImage>::finished, this, [this, watcher, base]() {
			watcher->deleteLater();
			if (m_base != base) return;
			const auto image = watcher->result();
			m_fade.stop();
			m_previous = m_backdrop;
			m_backdrop = QPixmap::fromImage(image);
			const QColor tint = image.isNull() ? QColor(72, 140, 255)
			                                   : image.scaled(1, 1, Qt::IgnoreAspectRatio,
			                                                  Qt::SmoothTransformation).pixelColor(0, 0);
			m_accent = QColor::fromHsv(qMax(0, tint.hsvHue()), 145, 255);
			m_blend = 0;
			m_fade.start();
		});
		watcher->setFuture(QtConcurrent::run([base]() {
			auto image = QImage::fromData(GameContent::ReadFile(
			    base, QStringLiteral("sce_sys/pic0.png"), GameContent::MaxImageSize));
			if (image.isNull()) {
				image = QImage::fromData(GameContent::ReadFile(
				    base, QStringLiteral("sce_sys/icon0.png"), GameContent::MaxImageSize));
				if (!image.isNull()) image = image.scaledToWidth(32, Qt::SmoothTransformation);
			}
			if (image.width() > 2560) image = image.scaledToWidth(2560, Qt::SmoothTransformation);
			return image;
		}));
	});
}

void CoverFlow::hideEvent(QHideEvent* event) {
	m_slide.stop();
	m_position = m_index;
	LoadBackdrop({});
	QOpenGLWidget::hideEvent(event);
}

void CoverFlow::Choose(int position) {
	if (position < 0 || position >= m_rows.size()) return;
	auto* item = m_tree->topLevelItem(m_rows[position]);
	if (item && !item->isHidden()) m_tree->setCurrentItem(item, GAME_NAME_COLUMN);
}

void CoverFlow::Move(int step) {
	const int n = m_rows.size();
	if (n >= 5) Choose(((m_index + step) % n + n) % n);
	else if (n > 0) Choose(qBound(0, m_index + step, n - 1));
}

void CoverFlow::keyPressEvent(QKeyEvent* event) {
	switch (event->key()) {
		case Qt::Key_Left: Move(-1); break;
		case Qt::Key_Right: Move(1); break;
		case Qt::Key_PageUp: Move(-5); break;
		case Qt::Key_PageDown: Move(5); break;
		case Qt::Key_Home: Choose(0); break;
		case Qt::Key_End: Choose(m_rows.size() - 1); break;
		case Qt::Key_Enter:
		case Qt::Key_Return:
			if (m_index >= 0 && !event->isAutoRepeat()) emit Activate();
			break;
		default: QOpenGLWidget::keyPressEvent(event);
	}
}

void CoverFlow::wheelEvent(QWheelEvent* event) {
	const auto d = event->angleDelta();
	m_wheel += std::abs(d.x()) > std::abs(d.y()) ? d.x() : d.y();
	if (std::abs(m_wheel) >= 120) {
		Move(-m_wheel / 120);
		m_wheel %= 120;
	}
	event->accept();
}

int CoverFlow::Hit(const QPointF& point) const {
	for (auto i = m_hits.crbegin(); i != m_hits.crend(); ++i)
		if (i->first.containsPoint(point, Qt::OddEvenFill)) return i->second;
	return -1;
}

void CoverFlow::ShowNavigation() {
	m_hover = Hint::None;
	unsetCursor();
	m_navigation.stop();
	m_navigation.setCurrentTime(0);
	m_navigation.setDirection(QAbstractAnimation::Forward);
	m_navigation.start();
	m_dismiss.start();
}

CoverFlow::Hint CoverFlow::NavigationHit(const QPointF& point) const {
	if (m_previous_button.contains(point)) return Hint::Previous;
	if (m_next_button.contains(point)) return Hint::Next;
	if (m_full.contains(point)) return Hint::Fullscreen;
	return Hint::None;
}

void CoverFlow::mouseMoveEvent(QMouseEvent* event) {
	const auto point = event->position();
	if (window()->isFullScreen() && point.y() < 84) {
		m_navigation.setDirection(QAbstractAnimation::Forward);
		if (m_navigation.currentTime() < m_navigation.duration()) m_navigation.start();
		m_dismiss.start();
	}
	const auto hover = NavigationHit(point);
	if (hover != m_hover) {
		m_hover = hover;
		if (hover != Hint::None) setCursor(Qt::PointingHandCursor);
		else {
			unsetCursor();
			m_dismiss.start();
		}
		update();
	}
	QOpenGLWidget::mouseMoveEvent(event);
}

void CoverFlow::leaveEvent(QEvent* event) {
	m_hover = Hint::None;
	unsetCursor();
	m_dismiss.start();
	update();
	QOpenGLWidget::leaveEvent(event);
}

void CoverFlow::mousePressEvent(QMouseEvent* event) {
	const auto point = event->position();
	switch (NavigationHit(point)) {
		case Hint::Previous: Move(-1); return;
		case Hint::Next: Move(1); return;
		case Hint::Fullscreen: emit ToggleFullscreen(); return;
		case Hint::None: break;
	}
	if (m_left.contains(point)) { Move(-1); return; }
	if (m_right.contains(point)) { Move(1); return; }
	const int hit = Hit(point);
	if (hit < 0) return;
	Choose(hit);
	if (event->button() == Qt::RightButton) emit Context(m_tree->currentItem());
}

void CoverFlow::mouseDoubleClickEvent(QMouseEvent* event) {
	if (event->button() == Qt::LeftButton && m_index >= 0 && Hit(event->position()) == m_index)
		emit Activate();
}

void CoverFlow::paintGL() {
	QPainter p(this);
	p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
	const qreal w = width(), h = height(), cx = w / 2, cy = h * .424;
	const qreal side = qMin(w * .31, h * .50);
	const qreal scale = qBound(.72, h / 760., 1.45);
	p.fillRect(rect(), QColor(8, 12, 22));
	const auto background = [&](const QPixmap& pix, qreal opacity) {
		if (pix.isNull()) return;
		QSizeF s = pix.size();
		s.scale(size(), Qt::KeepAspectRatioByExpanding);
		p.setOpacity(opacity);
		p.drawPixmap(QRectF((w - s.width()) / 2, (h - s.height()) / 2, s.width(), s.height()),
		             pix, pix.rect());
		p.setOpacity(1);
	};
	background(m_previous, 1);
	background(m_backdrop, m_blend);
	QLinearGradient shade(0, 0, 0, h);
	shade.setColorAt(0, QColor(4, 8, 18, 125));
	shade.setColorAt(.42, QColor(6, 9, 17, 158));
	shade.setColorAt(.76, QColor(5, 8, 16, 238));
	shade.setColorAt(1, QColor(3, 6, 12, 252));
	p.fillRect(rect(), shade);
	auto text = [&](const QRectF& box, const QString& label, int pixels, bool bold, QColor color) {
		auto f = font();
		f.setPixelSize(pixels);
		f.setWeight(bold ? QFont::DemiBold : QFont::Normal);
		p.setFont(f);
		p.setPen(color);
		p.drawText(box, Qt::AlignCenter, p.fontMetrics().elidedText(label, Qt::ElideRight, int(box.width())));
	};
	const bool full = window()->isFullScreen();
	const bool populated = m_index >= 0 && !m_rows.isEmpty() && m_tree->currentItem();
	const qreal opacity = full ? m_navigation.currentValue().toReal() : 1.;
	m_full = {};
	m_previous_button = m_next_button = {};
	if (opacity > 0.) {
		p.save();
		p.setOpacity(opacity);
		const qreal size = qBound(.85, h / 900., 1.24);
		const qreal width = populated ? 408 : 158;
		const QPointF origin(cx - width * size / 2., (16 - 8 * (1 - opacity)) * size);
		p.translate(origin);
		p.scale(size, size);
		const QRectF panel(0, 0, width, 44);
		p.setPen(Qt::NoPen);
		p.setBrush(QColor(0, 0, 0, 52));
		p.drawRoundedRect(panel.translated(0, 3), 12, 12);
		p.setPen(QPen(QColor(255, 255, 255, 46), 1));
		p.setBrush(QColor(10, 15, 26, 217));
		p.drawRoundedRect(panel, 12, 12);
		const auto key = [&](qreal x, qreal span, const QString& label) {
			const QRectF cap(x, 10, span, 24);
			p.setPen(QPen(QColor(255, 255, 255, 55), 1));
			p.setBrush(QColor(255, 255, 255, 22));
			p.drawRoundedRect(cap, 6, 6);
			text(cap, label, 12, true, Qt::white);
		};
		if (populated) {
			auto arrow = [&](qreal x, int sign, Hint hint, QRectF& hit) {
				if (opacity > .2) hit = QRectF(origin.x() + (x - 21) * size, origin.y(), 42 * size, 44 * size);
				if (m_hover == hint) {
					p.setPen(Qt::NoPen);
					p.setBrush(QColor(255, 255, 255, 32));
					p.drawRoundedRect(QRectF(x - 16, 6, 32, 32), 7, 7);
				}
				p.setPen(QPen(Qt::white, 2., Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
				p.drawPolyline(QPolygonF{{x - 2*sign, 16}, {x + 4*sign, 22}, {x - 2*sign, 28}});
			};
			arrow(23, -1, Hint::Previous, m_previous_button);
			arrow(135, 1, Hint::Next, m_next_button);
			text({44, 0, 70, 44}, tr("Browse"), 14, true, Qt::white);
			p.setPen(QColor(255, 255, 255, 54));
			for (int x: {158, 250}) p.drawLine(x, 13, x, 31);
			text({158, 0, 92, 44}, QStringLiteral("%1 / %2").arg(m_index + 1).arg(m_rows.size()),
			     14, true, m_accent.lighter(135));
		}
		const qreal x = width - 158;
		if (opacity > .2) m_full = QRectF(origin.x() + x * size, origin.y(), 158 * size, 44 * size);
		if (m_hover == Hint::Fullscreen) {
			p.setPen(Qt::NoPen);
			p.setBrush(QColor(255, 255, 255, 28));
			p.drawRoundedRect(QRectF(x + 4, 4, 150, 36), 8, 8);
		}
		key(x + 13, 36, full ? tr("Esc") : tr("F11"));
		text({x + 52, 0, 96, 44}, full ? tr("Exit fullscreen") : tr("Fullscreen"), 13, true, Qt::white);
		p.restore();
	}
	m_hits.clear();
	if (m_index < 0 || m_rows.isEmpty() || !m_tree->currentItem()) {
		text(rect(), m_tree->topLevelItemCount() ? tr("No matching games") : tr("No games in the library"),
		     22, true, Qt::white);
		return;
	}
	QRadialGradient glow(cx, cy + side * .27, side * .93);
	auto accent = m_accent;
	accent.setAlpha(132);
	glow.setColorAt(0, accent);
	accent.setAlpha(0);
	glow.setColorAt(1, accent);
	p.fillRect(rect(), glow);
	QList<int> order;
	const int count = m_rows.size();
	const int visible = qMin(count, 15);
	const int first = count >= 5 ? qRound(m_position - (visible-1)*.5) : 0;
	for (int i = first; i < first + visible; ++i) order.append(i);
	std::sort(order.begin(), order.end(), [this](int a, int b) {
		return std::abs(a - m_position) > std::abs(b - m_position);
	});
	for (const int i: order) {
		const int row = (i % count + count) % count;
		auto* item = m_tree->topLevelItem(m_rows[row]);
		if (!item) continue;
		const qreal d = i - m_position, distance = std::abs(d), turn = qMin(1., distance);
		const qreal direction = d < 0 ? -1 : 1;
		const qreal x = cx + direction * side * (.83 * turn + .38 * qMax(0., distance - 1));
		const qreal r = side * .5 * (1 - .44 * turn);
		if (x + r < 0 || x - r > w) continue;
		const qreal y = cy + turn * side * .025;
		const qreal half = side * .5 * (1 - .21 * turn - .04 * qMin(4., qMax(0., distance - 1)));
		const qreal tilt = direction * turn * side * .06;
		const QPolygonF quad{{x-r, y-half+tilt}, {x+r, y-half-tilt},
		                     {x+r, y+half+tilt}, {x-r, y+half-tilt}};
		m_hits.append({quad, row});
		QTransform matrix;
		if (!QTransform::quadToQuad(QPolygonF{{0,0},{512,0},{512,512},{0,512}}, quad, matrix)) continue;
		const auto pix = item->data(GAME_NAME_COLUMN, Qt::UserRole + 2).toBool()
		                     ? QPixmap() : item->icon(GAME_NAME_COLUMN).pixmap(512, 512);
		p.save();
		p.setTransform(matrix);
		p.setPen(Qt::NoPen);
		for (int j = 5; j >= 1; --j) {
			p.setBrush(QColor(0, 0, 0, 30));
			p.drawRoundedRect(QRectF(-j*3, 8-j*3, 512+j*6, 512+j*6), 26, 26);
		}
		QPainterPath clip;
		clip.addRoundedRect(QRectF(0, 0, 512, 512), 22, 22);
		p.setClipPath(clip);
		p.fillPath(clip, QColor(23, 30, 46));
		if (pix.width() >= 96) p.drawPixmap(QRect(0,0,512,512), pix);
		else {
			const int hue = int(qHash(item->text(0)) % 360);
			QLinearGradient fill(0, 0, 512, 512);
			fill.setColorAt(0, QColor::fromHsv(hue, 180, 155));
			fill.setColorAt(1, QColor(9, 15, 32));
			p.fillPath(clip, fill);
			auto title = font();
			title.setPixelSize(34);
			title.setWeight(QFont::DemiBold);
			p.setFont(title);
			p.setPen(Qt::white);
			p.drawText(QRectF(32, 52, 448, 408), Qt::AlignCenter | Qt::TextWordWrap, item->text(0));
		}
		p.fillPath(clip, QColor(5, 9, 18, int(qMin(210., 76 * turn + 32 * qMax(0., distance - 1)))));
		p.setClipping(false);
		p.setBrush(Qt::NoBrush);
		p.setPen(QPen(QColor(255,255,255,int(220 - 160 * turn)), 3.5));
		p.drawPath(clip);
		p.restore();
		if (pix.width() >= 96) {
			p.save();
			p.translate(0, 2 * (y + half) + 6);
			p.scale(1, -1);
			p.setTransform(matrix, true);
			p.setClipPath(clip);
			p.setOpacity(.21 - .12 * turn);
			p.drawPixmap(QRect(0, 390, 512, 122), pix,
			             QRect(0, pix.height()*390/512, pix.width(), pix.height()*122/512));
			p.restore();
		}
	}
	QLinearGradient floor(0, cy + side * .5, 0, cy + side * .5 + side * .23);
	floor.setColorAt(0, QColor(5, 8, 16, 0));
	floor.setColorAt(1, QColor(5, 8, 16, 248));
	p.fillRect(QRectF(0, cy + side*.5, w, h), floor);
	const auto* item = m_tree->currentItem();
	text(QRectF(0, h*.734, w, h*.085), item->text(0), int(34*scale), true, Qt::white);
	QStringList meta;
	if (!item->text(1).isEmpty()) meta << item->text(1);
	if (item->text(2) != QStringLiteral("—")) meta << tr("Version %1").arg(item->text(2));
	if (!m_status.isEmpty()) meta << tr("Compatibility: %1").arg(m_status);
	if (!m_trophies.isEmpty()) meta << m_trophies;
	text(QRectF(12, h*.821, w-24, h*.055), meta.join(QStringLiteral("    ·    ")),
	     int(16*scale), false, QColor(210,220,239));
	m_left = QRectF(12, cy-23, 46, 46);
	m_right = QRectF(w-58, cy-23, 46, 46);
	for (const auto& button: {m_left, m_right}) {
		const bool left = button == m_left;
		if (count < 5 && (left ? m_index == 0 : m_index == count-1)) continue;
		p.setBrush(QColor(5,9,18,180));
		p.setPen(QPen(QColor(255,255,255,95), 1));
		p.drawEllipse(button);
		const auto center = button.center();
		const int sign = left ? -1 : 1;
		p.setPen(QPen(Qt::white, 2.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
		p.drawPolyline(QPolygonF{center+QPointF(-3*sign,-8), center+QPointF(5*sign,0),
		                         center+QPointF(-3*sign,8)});
	}
}
