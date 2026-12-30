#include "configurationListWidget.h"
#include "launcherNetwork.h"
#include "coverFlow.h"
#include "controllerPreview.h"

#include "additionalContentDialog.h"
#include "cheatFile.h"
#include "common/archive.h"
#include "common/trophies.h"
#include "compatibilityDatabase.h"
#include "configuration.h"
#include "configurationEditDialog.h"
#include "configurationItem.h"
#include "gameContent.h"
#include "launchServices.h"
#include "gameViews.h"
#include "inputMappingDialog.h"
#include "mainDialog.h"
#include "patchesDialog.h"
#include "trophyViewerDialog.h"

#include <QAbstractItemModel>
#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QCoreApplication>
#include <QCursor>
#include <QDesktopServices>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QTimer>
#include <QHeaderView>
#include <QIcon>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QKeySequence>
#include <QLineEdit>
#include <QListView>
#include <QListWidget>
#include <QLabel>
#include <QGridLayout>
#include <QBoxLayout>
#include <QDialogButtonBox>
#include <QToolButton>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QProcess>
#include <QProgressDialog>
#include <QPromise>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QSettings>
#include <QSignalBlocker>
#include <QSlider>
#include <QStyle>
#include <QTreeWidget>
#include <QUrl>
#include <QtConcurrentRun>
#include <QtCore>

#ifdef __linux__
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#endif

#include <algorithm>
#include <atomic>
#include <memory>
#include <vector>

#include "ui_configuration_list_widget.h"

constexpr char CONF_FILE_NAME[]    = "Kyty.ini";
constexpr char CONF_ORG_NAME[]     = "Kyty";
constexpr char CONF_APP_NAME[]     = "Kyty";
constexpr char CONF_SECTION_NAME[] = "GameConfigurations";
constexpr char CONF_LAUNCHER[]     = "Launcher";
constexpr char CONF_GAME_DIR[]     = "game_dir";
constexpr char CONF_GAME_DIRS[]    = "game_dirs";
constexpr char CONF_ADDONS_DIR[]   = "addons_dir";
constexpr char CONF_ADDCONT[]      = "AdditionalContent";
constexpr char CONF_GLOBAL[]       = "GlobalConfiguration";

static QString NormalizeGameDirectory(const QString& dir) {
	const auto trimmed = dir.trimmed();
	if (trimmed.isEmpty()) {
		return {};
	}

	return QDir::cleanPath(QDir(trimmed).absolutePath());
}

static QString PathKey(const QString& path) {
	auto normalized = NormalizeGameDirectory(path);
	if (normalized.isEmpty()) {
		normalized = QDir::cleanPath(path.trimmed());
	}
	if (normalized.isEmpty()) {
		return {};
	}

	// Keep cached lookups independent of network drive availability.
	const auto canonical = QDir::cleanPath(normalized);

#ifdef __linux__
	return canonical;
#else
	return canonical.toCaseFolded();
#endif
}

static QStringList NormalizeGameDirectories(const QStringList& dirs) {
	QStringList   dirs_ret;
	QSet<QString> seen;

	for (const auto& dir: dirs) {
		const auto normalized = NormalizeGameDirectory(dir);
		const auto key        = PathKey(normalized);
		if (normalized.isEmpty() || key.isEmpty() || seen.contains(key)) {
			continue;
		}

		seen.insert(key);
		dirs_ret.append(normalized);
	}

	return dirs_ret;
}

static QStringList SettingsStringList(const QVariant& value) {
	auto list = value.toStringList();
	if (!list.isEmpty()) {
		return list;
	}

	const auto text = value.toString();
	return text.isEmpty() ? QStringList() : QStringList({text});
}

static QStringList GetSaveDataDirs(const Configuration& info) {
	// The removal action must never reach a different profile or follow a
	// canonical path outside the tree protected by the pre-removal backup.
	const auto path = Launch::SavePath(Launch::Runtime(), info.title_id);
	if (path.isEmpty() || !QDir(path).exists()) return {};
	return {path};
}

ConfigurationListWidget::ConfigurationListWidget(QWidget* parent)
    : QWidget(parent), m_ui(new Ui::ConfigurationListWidget) {
	m_compatibility = new CompatibilityDatabase(
	    QCoreApplication::arguments().contains(QStringLiteral("--local")), this);
	m_ui->setupUi(this);
	m_windowed_horizontal = m_ui->horizontalLayout_2->contentsMargins();
	m_windowed_vertical = m_ui->verticalLayout->contentsMargins();

	m_search = new QLineEdit(this);
	m_search->setObjectName(QStringLiteral("search_line_edit"));
	m_search->setPlaceholderText(tr("Search name or serial"));
	m_search->setAccessibleName(tr("Search games by name or serial"));
	m_search->setToolTip(tr("Search games by name or serial (Ctrl+F)"));
	m_search->setClearButtonEnabled(true);
	m_search->setMinimumWidth(140);
	m_search->setMaximumWidth(320);

	m_ui->cfgs_list->setContextMenuPolicy(Qt::CustomContextMenu);
	m_ui->cfgs_list->setAllColumnsShowFocus(true);
	m_ui->cfgs_list->setTextElideMode(Qt::ElideMiddle);
	m_ui->cfgs_list->setIconSize(QSize(48, 48));
	m_ui->cfgs_list->setItemDelegateForColumn(GAME_NAME_COLUMN,
	                                          new GameListNameDelegate(m_ui->cfgs_list));
	m_ui->cfgs_list->setUniformRowHeights(true);
	m_ui->cfgs_list->setSortingEnabled(true);
	m_ui->cfgs_list->setColumnWidth(GAME_NAME_COLUMN, 320);
	m_ui->cfgs_list->setColumnWidth(GAME_SERIAL_COLUMN, 110);
	m_ui->cfgs_list->setColumnWidth(GAME_VERSION_COLUMN, 120);
	m_ui->cfgs_list->setColumnWidth(GAME_FIRMWARE_VERSION_COLUMN, 150);
	m_ui->cfgs_list->setColumnWidth(GAME_SIZE_COLUMN, 100);
	m_ui->cfgs_list->setColumnWidth(GAME_PATH_COLUMN, 320);
	m_ui->cfgs_list->setColumnWidth(GAME_STATUS_COLUMN, 150);
	m_ui->cfgs_list->setColumnWidth(GAME_COMMENT_COLUMN, 240);
	m_ui->cfgs_list->sortItems(GAME_NAME_COLUMN, Qt::AscendingOrder);
	SetupGameGrid(m_ui->cfgs_list, m_ui->cfgs_grid);
	m_flow = new CoverFlow(m_ui->cfgs_list, m_ui->game_views);
	m_ui->game_views->addWidget(m_flow);
	// The cover and backdrop stay unobstructed. Use one keyboard legend below the metadata.
	auto* footer = new QVBoxLayout(m_flow);
	footer->setContentsMargins(0, 0, 0, 0);
	footer->addStretch(88);
	auto* strip = new QWidget(m_flow);
	strip->setAttribute(Qt::WA_TranslucentBackground);
	strip->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
	footer->addWidget(strip, 12);
	auto* flow_actions = new QHBoxLayout;
	strip->setLayout(flow_actions);
	flow_actions->setContentsMargins(0, 0, 0, 0);
	flow_actions->setSpacing(12);
	flow_actions->addStretch();
	const auto flow_button = [this, flow_actions](const QString& name, const QString& shortcut) {
		auto* button = new QToolButton(m_flow);
		button->setText(name);
		button->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
		const int keyWidth = shortcut.size() > 5 ? 60 : 50;
		QPixmap cap((keyWidth + 6) * 2, 48);
		cap.setDevicePixelRatio(2);
		cap.fill(Qt::transparent);
		QPainter painter(&cap);
		painter.setRenderHint(QPainter::Antialiasing);
		painter.setBrush(QColor(39, 50, 68));
		painter.setPen(QColor(93, 111, 138));
		painter.drawRoundedRect(QRectF(.5, .5, keyWidth - 1., 23.), 5, 5);
		auto font = button->font();
		font.setPixelSize(12);
		font.setWeight(QFont::DemiBold);
		painter.setFont(font);
		painter.setPen(QColor(225, 234, 247));
		painter.drawText(QRect(0, 0, keyWidth, 24), Qt::AlignCenter, shortcut);
		painter.end();
		button->setIcon(QIcon(cap));
		button->setIconSize(QSize(keyWidth + 6, 24));
		button->setFocusPolicy(Qt::TabFocus);
		button->setAccessibleName(name);
		button->setToolTip(name + " (" + shortcut + ")");
		button->setCursor(Qt::PointingHandCursor);
		button->setStyleSheet("QToolButton {color:#d5dfef; background:transparent; font: 600 14px 'Segoe UI';"
		                      "padding:8px 12px; border:1px solid transparent; border-radius:6px;}"
		                      "QToolButton:hover,QToolButton:focus {background:#243247; color:white; border-color:#657c98;}"
		                      "QToolButton:pressed {background:#374f71;}"
		                      "QToolButton:disabled {color:#959aa5;}");
		flow_actions->addWidget(button);
		return button;
	};
	auto* run = flow_button(tr("Run"), tr("Enter"));
	run->setObjectName("coverRun");
	run->setEnabled(false);
	connect(run, &QToolButton::clicked, m_flow, &CoverFlow::Activate);
	auto* details = flow_button(tr("Game Details"), "Ctrl+I");
	flow_actions->addStretch();
	details->setEnabled(false);
	connect(this, &ConfigurationListWidget::Select, details, [this, details]() {
		details->setEnabled(m_selected_item != nullptr);
	});
	connect(details, &QToolButton::clicked, this, &ConfigurationListWidget::ShowDetails);
	connect(m_flow, &CoverFlow::Activate, this, [this]() {
		if (m_run_enabled && m_selected_item) emit Run();
	});
	connect(m_flow, &CoverFlow::ToggleFullscreen, this, &ConfigurationListWidget::ToggleFullscreen);
	connect(m_flow, &CoverFlow::Context, this, &ConfigurationListWidget::ShowContextMenu);
	connect(m_search, &QLineEdit::returnPressed, this, [this]() {
		if (CurrentView() == View::Flow) m_flow->setFocus();
	});
	m_ui->cfgs_grid->setContextMenuPolicy(Qt::CustomContextMenu);

	connect(m_ui->cfgs_list, &QTreeWidget::currentItemChanged, this,
	        &ConfigurationListWidget::SelectItem);
	connect(m_ui->cfgs_list, &QTreeWidget::itemDoubleClicked, this,
	        &ConfigurationListWidget::list_itemDoubleClicked);
	connect(m_ui->cfgs_list, &QTreeWidget::customContextMenuRequested, this,
	        [this](const QPoint& pos) { ShowContextMenu(m_ui->cfgs_list->itemAt(pos)); });
	connect(m_ui->cfgs_grid, &QListView::doubleClicked, this, [this](const QModelIndex& index) {
		list_itemDoubleClicked(m_ui->cfgs_list->itemFromIndex(index), GAME_NAME_COLUMN);
	});
	connect(m_ui->cfgs_grid, &QListView::customContextMenuRequested, this,
	        [this](const QPoint& pos) {
		        ShowContextMenu(m_ui->cfgs_list->itemFromIndex(m_ui->cfgs_grid->indexAt(pos)));
	        });
	connect(m_ui->cfgs_list->model(), &QAbstractItemModel::layoutChanged, this, [this]() {
		filter_configurations(m_search->text());
	});
	connect(m_search, &QLineEdit::textChanged, this,
	        &ConfigurationListWidget::filter_configurations);
	connect(m_compatibility, &CompatibilityDatabase::Updated, this,
	        &ConfigurationListWidget::ApplyCompatibility);

	ReadSettings();
	const auto profile = QFileInfo(m_settings_file).absoluteDir();
	if (!QDir().mkpath(profile.path()) ||
	    !m_database.Open(profile.filePath(QStringLiteral("KytyLibrary.sqlite")))) {
		QTimer::singleShot(0, this, [this]() {
			QMessageBox::warning(this, tr("Library database"),
			                     tr("Library caching and play history are unavailable. Check the settings folder permissions and SQLite driver."));
		});
	}
	if (m_compatibility->IsLocal()) {
		m_compatibility->Load();
	}
	QTimer::singleShot(0, this, &ConfigurationListWidget::ScanGameDirectory);
	if (!m_compatibility->IsLocal()) {
		m_compatibility->Load();
	}
}

ConfigurationListWidget::~ConfigurationListWidget() {
	if (m_scan) m_scan->cancel();
	qDeleteAll(m_custom_infos);
	delete m_ui;
}

int ConfigurationListWidget::GetColumnCount() const {
	return m_ui->cfgs_list->columnCount();
}

int ConfigurationListWidget::GetGameCount() const {
	return m_ui->cfgs_list->topLevelItemCount();
}

QString ConfigurationListWidget::GetColumnTitle(int column) const {
	const auto* header = m_ui->cfgs_list->headerItem();
	return header != nullptr ? header->text(column) : QString();
}

bool ConfigurationListWidget::IsColumnVisible(int column) const {
	return !m_ui->cfgs_list->isColumnHidden(column);
}

void ConfigurationListWidget::SetColumnVisible(int column, bool visible) {
	m_ui->cfgs_list->setColumnHidden(column, !visible);
	WriteSettings();
}

void ConfigurationListWidget::SetRunEnabled(bool enabled) {
	m_run_enabled = enabled;
	m_flow->findChild<QToolButton*>("coverRun")->setEnabled(enabled);
}

void ConfigurationListWidget::SetControllerPreview(ControllerPreview* preview) {
	m_controller_preview = preview;
	m_flow->SetController(preview);
	preview->SetNavigationEnabled(CurrentView() == View::Flow);
}

ConfigurationListWidget::View ConfigurationListWidget::CurrentView() const {
	if (m_ui->game_views->currentWidget() == m_flow) return View::Flow;
	return m_ui->game_views->currentWidget() == m_ui->cfgs_grid ? View::Grid : View::List;
}

int ConfigurationListWidget::GridIconWidth() const {
	return m_ui->cfgs_grid->iconSize().width();
}

ConfigurationItem* ConfigurationListWidget::FlowStartItem() {
	auto* list = m_ui->cfgs_list;
	if (!list->topLevelItemCount()) return nullptr;
	const auto history = m_start_at_last_played ? m_database.History() : QMap<QString, PlayStats>{};
	ConfigurationItem* selected = nullptr;
	qint64 latest = 0;
	for (int i = 0; i < list->topLevelItemCount(); ++i) {
		auto* game = static_cast<ConfigurationItem*>(list->topLevelItem(i));
		if (game->isHidden()) continue;
		if (!selected) selected = game;
		if (history.isEmpty()) break;
		const auto last = history.value(game->GetInfo().game_path).last;
		if (!game->Offline() && last > latest) {
			latest = last;
			selected = game;
		}
	}
	return selected;
}

void ConfigurationListWidget::SetStartAtLastPlayed(bool enabled) {
	m_start_at_last_played = enabled;
	if (CurrentView() == View::Flow) m_ui->cfgs_list->setCurrentItem(FlowStartItem());
	WriteSettings();
}

void ConfigurationListWidget::SetFullscreenMargins(bool fullscreen) {
	m_flow->ShowNavigation();
	if (fullscreen) {
		m_ui->gridLayout->setContentsMargins(0, 0, 0, 0);
	} else {
		m_ui->gridLayout->unsetContentsMargins();
	}
	m_ui->horizontalLayout_2->setContentsMargins(fullscreen ? QMargins{} : m_windowed_horizontal);
	m_ui->verticalLayout->setContentsMargins(fullscreen ? QMargins{} : m_windowed_vertical);
}

void ConfigurationListWidget::SetView(View mode) {
	if (m_controller_preview) m_controller_preview->SetNavigationEnabled(mode == View::Flow);
	if (mode == View::Flow) {
		if (CurrentView() == View::Flow) {
			m_flow->setFocus();
			return;
		}
		m_ui->game_views->SetBackgroundImage({});
		m_ui->game_views->setCurrentWidget(m_flow);
		m_ui->cfgs_list->setCurrentItem(FlowStartItem());
		m_flow->setFocus();
		RefreshFlow();
		return;
	}
	++m_flow_generation;
	auto* view = mode == View::Grid ? static_cast<QAbstractItemView*>(m_ui->cfgs_grid) : m_ui->cfgs_list;
	m_ui->game_views->setCurrentWidget(view);
	m_ui->game_views->SetBackgroundImage(m_selected_item && !m_selected_item->Offline()
	                                        ? m_selected_item->GetInfo().basedir : QString());
	view->setCurrentIndex(view->currentIndex().siblingAtColumn(GAME_NAME_COLUMN));
	view->scrollTo(view->currentIndex());
	view->setFocus();
}

void ConfigurationListWidget::SetGridSize(int width) {
	m_ui->cfgs_grid->setIconSize(QSize(width, width));
}

void ConfigurationListWidget::EditPatches() {
	if (m_selected_item != nullptr &&
	    Cheats::IsSupportedTitleId(m_selected_item->GetInfo().title_id)) {
		auto* dialog = new PatchesDialog(m_selected_item->GetInfo(), this);
		dialog->show();
	}
}

void ConfigurationListWidget::WriteSettings() {
	QFile                      file = QFile(QDir(".").absoluteFilePath(CONF_FILE_NAME));
	std::unique_ptr<QSettings> s;
	if (m_compatibility->IsLocal() || file.exists()) {
		s = std::make_unique<QSettings>(CONF_FILE_NAME, QSettings::IniFormat);
	} else {
#ifdef __linux__
		s = std::make_unique<QSettings>(QSettings::IniFormat, QSettings::UserScope, CONF_ORG_NAME,
		                                CONF_APP_NAME);
#else
		s = std::make_unique<QSettings>(QSettings::IniFormat, QSettings::SystemScope, CONF_ORG_NAME,
		                                CONF_APP_NAME);
#endif
	}

	MainDialog::WriteSettings(*s);
	ConfigurationEditDialog::WriteSettings(*s);

	s->beginGroup(CONF_LAUNCHER);
	m_game_dirs = NormalizeGameDirectories(m_game_dirs);
	s->setValue(CONF_GAME_DIRS, m_game_dirs);
	s->setValue(CONF_ADDONS_DIR, m_addons_dir);
	s->setValue("library_view", static_cast<int>(CurrentView()));
	s->setValue("cover_flow_last_played", m_start_at_last_played);
	s->setValue("allow_online_features", LauncherNetwork::allowed.load());
	s->setValue("grid_view", CurrentView() == View::Grid);
	s->setValue("grid_icon_width", GridIconWidth());
	s->remove(CONF_GAME_DIR);
	s->endGroup();

	s->remove(CONF_ADDCONT);
	s->beginGroup(CONF_ADDCONT);
	for (auto it = m_addcont.constBegin(); it != m_addcont.constEnd(); ++it) {
		s->setValue(it.key(), it.value());
	}
	s->endGroup();

	s->remove(CONF_GLOBAL);
	s->beginGroup(CONF_GLOBAL);
	m_global_info.WriteSettings(s.get());
	m_global_info.controller.WriteSettings(s.get());
	s->endGroup();

	s->remove(CONF_SECTION_NAME);
	s->beginWriteArray(CONF_SECTION_NAME);
	int i = 0;
	for (auto it = m_custom_infos.constBegin(); it != m_custom_infos.constEnd(); ++it) {
		s->setArrayIndex(i++);
		it.value()->WriteSettings(s.get());
	}
	s->endArray();
}

void ConfigurationListWidget::ReadSettings() {
	QFile                      file = QFile(QDir(".").absoluteFilePath(CONF_FILE_NAME));
	std::unique_ptr<QSettings> s;
	if (m_compatibility->IsLocal() || file.exists()) {
		s = std::make_unique<QSettings>(CONF_FILE_NAME, QSettings::IniFormat);
	} else {
#ifdef __linux__
		s = std::make_unique<QSettings>(QSettings::IniFormat, QSettings::UserScope, CONF_ORG_NAME,
		                                CONF_APP_NAME);
#else
		s = std::make_unique<QSettings>(QSettings::IniFormat, QSettings::SystemScope, CONF_ORG_NAME,
		                                CONF_APP_NAME);
#endif
	}

	m_settings_file = s->fileName();

	MainDialog::ReadSettings(*s);
	ConfigurationEditDialog::ReadSettings(*s);

	s->beginGroup(CONF_LAUNCHER);
	SetGridSize(qBound(128, s->value("grid_icon_width", 224).toInt(), 320));
	const int previous = s->value("grid_view", false).toBool() ? 1 : 0;
	m_start_at_last_played = s->value("cover_flow_last_played", true).toBool();
	LauncherNetwork::allowed = s->value("allow_online_features", false).toBool();
	SetView(static_cast<View>(qBound(0, s->value("library_view", previous).toInt(), 2)));
	m_game_dirs = NormalizeGameDirectories(SettingsStringList(s->value(CONF_GAME_DIRS)));
	if (m_game_dirs.isEmpty()) {
		m_game_dirs = NormalizeGameDirectories(SettingsStringList(s->value(CONF_GAME_DIR)));
	}
	m_addons_dir = NormalizeGameDirectory(s->value(CONF_ADDONS_DIR).toString());
	s->endGroup();

	m_addcont.clear();
	s->beginGroup(CONF_ADDCONT);
	for (const auto& title_id: s->childKeys()) {
		m_addcont.insert(title_id, SettingsStringList(s->value(title_id)));
	}
	s->endGroup();

	s->beginGroup(CONF_GLOBAL);
	if (!s->childKeys().isEmpty()) {
		m_global_info.ReadSettings(s.get());
	}
	m_global_info.controller.ReadSettings(s.get());
	s->endGroup();

	qDeleteAll(m_custom_infos);
	m_custom_infos.clear();

	int size = s->beginReadArray(CONF_SECTION_NAME);

	for (int i = 0; i < size; i++) {
		s->setArrayIndex(i);
		auto* info = new Configuration;
		info->ReadSettings(s.get());
		info->custom_settings = true;
		if (!info->game_path.isEmpty()) {
			m_custom_infos.insert(info->game_path, info);
		} else {
			delete info;
		}
	}
	s->endArray();
}

void ConfigurationListWidget::ApplyCompatibility() {
	const bool sorting_enabled = m_ui->cfgs_list->isSortingEnabled();
	const int  sort_column     = m_ui->cfgs_list->sortColumn();
	const auto sort_order      = m_ui->cfgs_list->header()->sortIndicatorOrder();
	m_ui->cfgs_list->setSortingEnabled(false);

	for (int index = 0; index < m_ui->cfgs_list->topLevelItemCount(); index++) {
		auto*       item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->topLevelItem(index));
		const auto& title_id = item->GetInfo().title_id;
		const auto* entry    = m_compatibility->Find(title_id);
		item->GetInfo().game_status =
		    entry != nullptr ? entry->status : Configuration::GameStatus::Unknown;
		item->GetInfo().game_comment = entry != nullptr ? entry->comment : QString();

		const QSignalBlocker blocker(item->GetStatusCombo());
		item->Update();
		item->SetCompatibilityEditable(!title_id.trimmed().isEmpty());
	}

	m_ui->cfgs_list->setSortingEnabled(sorting_enabled);
	if (sorting_enabled) {
		m_ui->cfgs_list->sortItems(sort_column, sort_order);
	}
}

std::unique_ptr<Configuration>
ConfigurationListWidget::CreateConfiguration(const ConfigurationItem& item) const {
	auto        info   = std::make_unique<Configuration>();
	const auto* custom = m_custom_infos.value(item.GetInfo().game_path);
	info->CopyGameInfoFrom(item.GetInfo());
	info->CopyEmulatorSettingsFrom(custom != nullptr ? *custom : m_global_info);
	info->controller = m_global_info.controller;
	if (custom != nullptr && !custom->elf.isEmpty()) {
		info->elf = custom->elf;
	}
	info->host_input_mapping = m_global_info.host_input_mapping;
	info->addons_dir         = m_addons_dir;
	info->addcont            = m_addcont.value(item.GetInfo().title_id.trimmed().toUpper());
	return info;
}

static QString GetJsonString(const QJsonObject& obj, const QString& key) {
	return obj.value(key).toString().trimmed();
}

static QString GetLocalizedTitleName(const QJsonObject& root) {
	const auto localized = root.value(QStringLiteral("localizedParameters")).toObject();
	if (localized.isEmpty()) {
		return {};
	}

	const auto default_language = GetJsonString(localized, QStringLiteral("defaultLanguage"));
	if (!default_language.isEmpty()) {
		const auto title = GetJsonString(localized.value(default_language).toObject(),
		                                 QStringLiteral("titleName"));
		if (!title.isEmpty()) {
			return title;
		}
	}

	const auto english_title = GetJsonString(localized.value(QStringLiteral("en-US")).toObject(),
	                                         QStringLiteral("titleName"));
	if (!english_title.isEmpty()) {
		return english_title;
	}

	for (auto it = localized.constBegin(); it != localized.constEnd(); ++it) {
		const auto title = GetJsonString(it.value().toObject(), QStringLiteral("titleName"));
		if (!title.isEmpty()) {
			return title;
		}
	}

	return {};
}

static QString GetFirmwareVersion(const QJsonObject& root) {
	const auto encoded = GetJsonString(root, QStringLiteral("requiredSystemSoftwareVersion"));
	static const QRegularExpression version_pattern(
	    QStringLiteral("^0[xX]([0-9]{6})[0-9A-Fa-f]{10}$"));
	const auto match = version_pattern.match(encoded);
	if (!match.hasMatch()) {
		return {};
	}

	const auto digits = match.captured(1);
	bool       valid  = false;
	const int  major  = digits.left(2).toInt(&valid, 10);
	if (!valid) {
		return {};
	}

	QString    version = QStringLiteral("%1.%2").arg(major).arg(digits.mid(2, 2));
	const auto patch   = digits.mid(4, 2);
	if (patch != QStringLiteral("00")) {
		version += QStringLiteral(".") + patch;
	}

	return version;
}

static GameMetadata GetGameMetadata(const QByteArray& param_data, const QString& fallback) {
	GameMetadata ret;
	ret.title_name = fallback;

	if (param_data.isEmpty()) {
		return ret;
	}

	QJsonParseError parse_error;
	const auto      doc = QJsonDocument::fromJson(param_data, &parse_error);
	if (parse_error.error != QJsonParseError::NoError || !doc.isObject()) {
		return ret;
	}

	const auto root  = doc.object();
	const auto title = GetLocalizedTitleName(root);
	if (!title.isEmpty()) {
		ret.title_name = title;
	}

	ret.title_id = GetJsonString(root, QStringLiteral("titleId"));
	if (ret.title_id.isEmpty()) {
		const auto content_id = GetJsonString(root, QStringLiteral("contentId"));
		if (content_id.size() == 36 && content_id[6] == '-' && content_id[16] == '_') {
			ret.title_id = content_id.mid(7, 9);
		}
	}
	ret.gameVersion = GetJsonString(root, QStringLiteral("appVersion"));
	if (ret.gameVersion.isEmpty()) {
		ret.gameVersion = GetJsonString(root, QStringLiteral("contentVersion"));
	}
	ret.firmwareVer       = GetFirmwareVersion(root);
	const auto attribute3 = root.value(QStringLiteral("attribute3")).toInteger();
	ret.pro_supported     = (attribute3 & (1 << 22)) != 0;
	ret.vr_supported      = (attribute3 & 0xC00) != 0;

	const auto intents  = root.value("gameIntent").toObject().value("permittedIntents").toArray();
	ret.activity_intent = std::any_of(intents.begin(), intents.end(), [](const QJsonValue& intent) {
		return intent.toObject().value("intentType").toString() == "launchActivity";
	});

	return ret;
}

static void SetGameFiles(Configuration& info, const QString& game_dir, const QString& game_path,
                         const GameMetadata& metadata, bool archive) {
	const QFileInfo game(game_dir);

	info.game_path     = game_path;
	info.basedir       = archive ? game.absoluteFilePath() : QDir(game_dir).absolutePath();
	info.name          = metadata.title_name;
	info.title_id      = metadata.title_id;
	info.gameVersion   = metadata.gameVersion;
	info.firmwareVer   = metadata.firmwareVer;
	info.pro_supported = metadata.pro_supported;
	info.vr_supported  = metadata.vr_supported;

	if (info.name.isEmpty()) {
		info.name = archive ? game.completeBaseName() : QDir(game_dir).dirName();
	}
	info.activity_intent = metadata.activity_intent;
}

static Configuration* FindCustomInfo(QMap<QString, Configuration*>* custom_infos,
                                     const QString& game_path, const QString& legacy_game_path) {
	auto custom = custom_infos->find(game_path);
	if (custom != custom_infos->end()) {
		return custom.value();
	}

	custom = custom_infos->find(legacy_game_path);
	if (custom == custom_infos->end()) {
		return nullptr;
	}

	auto* info = custom.value();
	custom_infos->erase(custom);
	info->game_path = game_path;
	custom_infos->insert(game_path, info);

	return info;
}

bool ConfigurationListWidget::EnsureGameDirectory() {
	if (HasValidGameDirectory()) {
		return true;
	}

	QMessageBox::information(this, tr("Game folders"),
	                         tr("Add at least one game folder in global settings."));
	edit_global_settings();

	return HasValidGameDirectory();
}


void ConfigurationListWidget::AddGameDirectory(const QString& directory) {
	if (directory.trimmed().isEmpty()) {
		return;
	}
	const auto normalized = NormalizeGameDirectories({directory});
	for (const auto& dir: normalized) {
		if (!m_game_dirs.contains(dir)) {
			m_game_dirs.append(dir);
		}
	}
	m_game_dirs = NormalizeGameDirectories(m_game_dirs);
	WriteSettings();
}

bool ConfigurationListWidget::HasValidGameDirectory() const {
	// A mapped drive may be offline. Let the worker check availability.
	return !m_game_dirs.isEmpty();
}

using LibraryEntries = std::vector<LibraryEntry>;

static void DiscoverLibrary(QPromise<LibraryEntries>& promise, const QStringList& directories,
                            const LibraryEntries& previous) {
	LibraryEntries results;
	QString source;
	const QString eboot_name = QStringLiteral("eboot.bin");
	QSet<QString> found_games;
	const auto add_game = [&found_games, &eboot_name, &results, &source](const QString& base, const QString& game_path,
	                                       const QString& legacy_game_path, const QString& fallback,
	                                       bool archive) {
		const QString game_key = PathKey(game_path);
		if (game_key.isEmpty() || found_games.contains(game_key)) {
			return;
		}
		// Reuse the archive index for validation and metadata reads.
		const auto reader = archive ? Common::OpenArchive(GameContent::ToPath(base)) : nullptr;
		if (archive && (reader == nullptr || !GameContent::FileExists(base, eboot_name))) {
			return;
		}
		found_games.insert(game_key);

		const auto metadata =
		    GetGameMetadata(GameContent::ReadFile(base, QStringLiteral("sce_sys/param.json"),
		                                          GameContent::MaxMetadataSize),
		                    fallback);
		const auto stamp = [](const QString& file) {
			const QFileInfo f(file);
			return f.lastModified().toMSecsSinceEpoch() ^ f.size();
		};
		const qint64 artwork = archive ? stamp(base) :
		    stamp(base + "/sce_sys/icon0.png") ^ (stamp(base + "/sce_sys/pic0.png") * 3);
		results.push_back({base, game_path, legacy_game_path, metadata, archive, source, artwork});
	};
	const auto scan_archives = [&add_game](const QDir& directory, const QDir& root) {
		const auto entries = directory.entryInfoList(QDir::Files | QDir::NoSymLinks, QDir::Name);
		for (const auto& archive: entries) {
			const auto base = archive.absoluteFilePath();
			if (!Common::IsSupportedArchive(GameContent::ToPath(base))) {
				continue;
			}
			add_game(base, QDir::cleanPath(base), root.relativeFilePath(base),
			         archive.completeBaseName(), true);
		}
	};

	for (const auto& root_path: directories) {
		if (promise.isCanceled()) return;
		QDir root(root_path);
		source = root_path;
		if (root_path.isEmpty() || !root.exists() || !root.isReadable()) {
			for (auto e : previous) {
				if (e.root != root_path || found_games.contains(PathKey(e.game_path))) continue;
				found_games.insert(PathKey(e.game_path));
				e.offline = true;
				results.push_back(std::move(e));
			}
			continue;
		}

		// The package installer registers the game directory itself.
		if (root.exists(eboot_name)) {
			add_game(root.absolutePath(), NormalizeGameDirectory(root.absolutePath()),
			         root.dirName(), root.dirName(), false);
			continue;
		}
		scan_archives(root, root);
		QList<QDir> pending_dirs;
		const auto  root_subdirs =
		    root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
		for (const auto& subdir: root_subdirs) {
			if (subdir.fileName().startsWith(QStringLiteral(".kyty-install-"))) continue;
			pending_dirs.append(QDir(subdir.absoluteFilePath()));
		}

		while (!pending_dirs.isEmpty()) {
			if (promise.isCanceled()) return;
			QDir game_dir = pending_dirs.takeFirst();
			scan_archives(game_dir, root);

			if (game_dir.exists(eboot_name)) {
				const QString game_path        = NormalizeGameDirectory(game_dir.absolutePath());
				const QString legacy_game_path = root.relativeFilePath(game_dir.absolutePath());
				add_game(game_dir.absolutePath(), game_path, legacy_game_path, game_dir.dirName(),
				         false);
				continue;
			}

			const auto subdirs =
			    game_dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
			for (const auto& subdir: subdirs) {
				if (subdir.fileName().startsWith(QStringLiteral(".kyty-install-"))) continue;
				pending_dirs.append(QDir(subdir.absoluteFilePath()));
			}
		}
	}

	promise.addResult(std::move(results));
}

void ConfigurationListWidget::ScanGameDirectory() {
	if (m_initial_scan && !m_scan) {
		m_snapshot = m_database.Load(m_game_dirs);
		if (!m_snapshot.empty()) ApplyLibrary(m_snapshot, false);
	}
	// Leave the current library usable while a slow or remote folder is being read.
	if (m_scan != nullptr) {
		m_scan->cancel();
		m_scan->deleteLater();
	}
	auto* watcher = new QFutureWatcher<LibraryEntries>(this);
	m_scan = watcher;
	emit Scanning(true);
	connect(watcher, &QFutureWatcher<LibraryEntries>::finished, this, [this, watcher]() {
		if (watcher == m_scan) FinishScan();
	});
	watcher->setFuture(QtConcurrent::run(DiscoverLibrary, m_game_dirs, m_snapshot));
}

void ConfigurationListWidget::FinishScan() {
	if (!m_scan || !m_scan->isFinished()) return;
	// Editors and context menus can still hold a pointer to the current row.
	if (QApplication::activeModalWidget() || QApplication::activePopupWidget()) {
		QTimer::singleShot(150, this, &ConfigurationListWidget::FinishScan);
		return;
	}
	auto* watcher = m_scan;
	m_scan = nullptr;
	watcher->deleteLater();
	emit Scanning(false);
	if (watcher->isCanceled()) return;
	auto entries = watcher->future().takeResult();
	const bool refresh = !m_initial_scan;
	m_initial_scan = false;
	if (!refresh && entries == m_snapshot && !entries.empty()) return;
	m_database.Save(entries);
	m_snapshot = std::move(entries);
	ApplyLibrary(m_snapshot, refresh);
}

void ConfigurationListWidget::ApplyLibrary(const LibraryEntries& entries, bool refresh) {
	// Commit an active inline editor before destroying its row or replacing its data.
	if (auto* focused = QApplication::focusWidget();
	    focused != nullptr && m_ui->cfgs_list->isAncestorOf(focused)) {
		m_ui->cfgs_list->setFocus();
	}

	const auto selected_path =
	    m_selected_item != nullptr ? m_selected_item->GetInfo().game_path : QString();
	const bool           sorting_enabled = m_ui->cfgs_list->isSortingEnabled();
	const int            sort_column     = m_ui->cfgs_list->sortColumn();
	const auto           sort_order      = m_ui->cfgs_list->header()->sortIndicatorOrder();
	const QSignalBlocker blocker(m_ui->cfgs_list);
	m_ui->cfgs_list->setSortingEnabled(false);
	m_selected_item = nullptr;

	// MainDialog tracks the running item, so keep its identity even if its
	// directory is no longer present. Other rows can be rebuilt from disk.
	QMap<QString, ConfigurationItem*> running_items;
	for (int index = m_ui->cfgs_list->topLevelItemCount() - 1; index >= 0; index--) {
		auto* item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->topLevelItem(index));
		if (item->IsRunning()) {
			running_items.insert(PathKey(item->GetInfo().game_path), item);
		} else {
			delete item;
		}
	}

	const auto add_game = [this, &running_items, refresh](const LibraryEntry& entry) {
		const auto& [base, game_path, legacy_game_path, metadata, archive, root, stamp, offline] = entry;
		const auto game_key = PathKey(game_path);
		auto info = std::make_unique<Configuration>();
		info->custom_settings =
		    FindCustomInfo(&m_custom_infos, game_path, legacy_game_path) != nullptr;

		SetGameFiles(*info, base, game_path, metadata, archive);
		const auto* compatibility = m_compatibility->Find(info->title_id);
		if (compatibility != nullptr) {
			info->game_status  = compatibility->status;
			info->game_comment = compatibility->comment;
		}

		if (auto* item = running_items.value(game_key); item != nullptr) {
			// Refresh metadata without losing the running row's identity.
			const QSignalBlocker status_blocker(item->GetStatusCombo());
			item->GetInfo().CopyGameInfoFrom(*info);
			item->Update(true);
			item->SetCompatibilityEditable(!item->GetInfo().title_id.trimmed().isEmpty());
			return;
		}

		auto* item = new ConfigurationItem(std::move(info), m_ui->cfgs_list, &m_database, stamp, offline, refresh);
		item->SetCompatibilityEditable(!item->GetInfo().title_id.trimmed().isEmpty());
		connect(item->GetStatusCombo(), &QComboBox::currentIndexChanged, item,
		        [this, item](int /*index*/) {
			        const auto& title_id = item->GetInfo().title_id;
			        if (title_id.trimmed().isEmpty()) {
				        return;
			        }
			        item->GetInfo().game_status = static_cast<Configuration::GameStatus>(
			            item->GetStatusCombo()->currentData().toInt());
			        item->Update();
			        m_compatibility->SetStatus(title_id, item->GetInfo().game_status);
			        m_ui->cfgs_list->setCurrentItem(item);
			        SelectItem(item);
		        });
		connect(item->GetCommentEdit(), &QLineEdit::editingFinished, item, [this, item]() {
			const auto& title_id = item->GetInfo().title_id;
			if (title_id.trimmed().isEmpty()) {
				return;
			}
			item->GetInfo().game_comment = item->GetCommentEdit()->text();
			item->Update();
			m_compatibility->SetComment(title_id, item->GetInfo().game_comment);
			m_ui->cfgs_list->setCurrentItem(item);
			SelectItem(item);
		});
	};
	for (const auto& entry: entries) add_game(entry);
	m_ui->cfgs_list->setSortingEnabled(sorting_enabled);
	if (sorting_enabled) {
		m_ui->cfgs_list->sortItems(sort_column, sort_order);
	}
	filter_configurations(m_search->text());

	ConfigurationItem* selected_item = nullptr;
	for (int index = 0; index < m_ui->cfgs_list->topLevelItemCount(); index++) {
		auto* item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->topLevelItem(index));
		if (!item->isHidden() && item->GetInfo().game_path == selected_path) {
			selected_item = item;
			break;
		}
	}
	if (!selected_item && CurrentView() == View::Flow) {
		selected_item = FlowStartItem();
	}
	m_ui->cfgs_list->setCurrentItem(selected_item);
	SelectItem(selected_item);
	if (CurrentView() == View::Flow && !selected_item) m_flow->Refresh();
}

void ConfigurationListWidget::edit_configuration() {
	auto* item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->currentItem());
	if (item == nullptr) {
		return;
	}

	auto                    info = CreateConfiguration(*item);
	ConfigurationEditDialog dlg(*info, this);
	dlg.setWindowTitle(tr("Edit game config"));
	connect(&dlg, &ConfigurationEditDialog::PreviewControllerColor, this,
	        &ConfigurationListWidget::PreviewControllerColor);

	if (dlg.exec() == QDialog::Accepted) {
		info->custom_settings           = true;
		item->GetInfo().custom_settings = true;
		auto game_path                  = info->game_path;
		delete m_custom_infos.take(game_path);
		m_custom_infos.insert(game_path, info.release());
		WriteSettings();
		item->Update();
		SelectItem(item);
	} else {
		emit Select();
	}
}

void ConfigurationListWidget::delete_configuartion() {
	auto* item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->currentItem());
	if (item == nullptr || !item->GetInfo().custom_settings) {
		return;
	}

	if (QMessageBox::Yes == QMessageBox::question(this, tr("Clear game config"),
	                                              tr("Clear this game's config and use global settings?"))) {
		delete m_custom_infos.take(item->GetInfo().game_path);
		item->GetInfo().custom_settings = false;
		WriteSettings();
		item->Update();
		SelectItem(item);
	}
}

void ConfigurationListWidget::edit_global_settings() {
	Configuration info;
	info.CopyEmulatorSettingsFrom(m_global_info);
	info.controller = m_global_info.controller;
	info.name = tr("Global settings");

	ConfigurationEditDialog dlg(info, this);
	dlg.setWindowTitle(tr("Global settings"));
	dlg.SetGlobalSettings(m_game_dirs, m_addons_dir);
	connect(&dlg, &ConfigurationEditDialog::PreviewControllerColor, this,
	        &ConfigurationListWidget::PreviewControllerColor);
	connect(&dlg, &ConfigurationEditDialog::ImportGameSettings, this,
	        [this, &dlg]() { ImportGameSettings(&dlg); });
	connect(&dlg, &ConfigurationEditDialog::ExportGameSettings, this,
	        [this, &dlg]() { ExportGameSettings(&dlg); });

	if (dlg.exec() == QDialog::Accepted) {
		m_global_info.CopyEmulatorSettingsFrom(info);
		m_global_info.controller     = info.controller;
		const auto game_dirs         = NormalizeGameDirectories(dlg.GetGameDirectories());
		const bool game_dirs_changed = game_dirs != m_game_dirs;
		m_game_dirs                  = game_dirs;
		m_addons_dir                 = NormalizeGameDirectory(dlg.GetAddonsDirectory());
		WriteSettings();
		if (game_dirs_changed) {
			ScanGameDirectory();
		}
	}
	SelectItem(m_ui->cfgs_list->currentItem());
}

static bool IsGameSettingsTitleId(const QString& title_id) {
	static const QRegularExpression pattern(QStringLiteral("\\APPSA[0-9]{5}\\z"));
	return pattern.match(title_id).hasMatch();
}

void ConfigurationListWidget::ImportGameSettings(QWidget* parent) {
	const auto path = QFileDialog::getOpenFileName(parent, tr("Import game configs"), {},
	                                               tr("JSON files (*.json)"));
	if (path.isEmpty()) {
		return;
	}
	QFile file(path);
	if (!file.open(QIODevice::ReadOnly)) {
		QMessageBox::warning(parent, tr("Import failed"), file.errorString());
		return;
	}
	const auto document = QJsonDocument::fromJson(file.readAll());
	if (!document.isObject() || document.object().isEmpty()) {
		QMessageBox::warning(
		    parent, tr("Import failed"),
		    tr("Expected a JSON object containing game configs keyed by PPSA code."));
		return;
	}
	const auto settings = document.object();
	for (auto it = settings.constBegin(); it != settings.constEnd(); ++it) {
		Configuration info;
		QString       error;
		if (!IsGameSettingsTitleId(it.key()) || !it.value().isObject() ||
		    it.value().toObject().isEmpty() ||
		    !info.SetGameSettings(it.value().toObject(), error)) {
			QMessageBox::warning(parent, tr("Import failed"),
			                     tr("Invalid game config for %1. %2").arg(it.key(), error));
			return;
		}
	}
	struct ImportedGame {
		ConfigurationItem*             item;
		std::unique_ptr<Configuration> info;
	};
	std::vector<ImportedGame> imported;
	auto                      unmatched = settings.keys();
	for (int index = 0; index < m_ui->cfgs_list->topLevelItemCount(); ++index) {
		auto*      item     = static_cast<ConfigurationItem*>(m_ui->cfgs_list->topLevelItem(index));
		const auto title_id = item->GetInfo().title_id.trimmed().toUpper();
		if (!settings.contains(title_id)) {
			continue;
		}
		auto    info = CreateConfiguration(*item);
		QString error;
		if (!info->SetGameSettings(settings.value(title_id).toObject(), error)) {
			QMessageBox::warning(parent, tr("Import failed"),
			                     tr("Invalid game config for %1. %2").arg(title_id, error));
			return;
		}
		info->custom_settings = true;
		imported.push_back({item, std::move(info)});
		unmatched.removeAll(title_id);
	}
	auto message = imported.empty() ? tr("No matching games found in the library.")
	                                : tr("Configs will be updated for the following games:\n");
	for (const auto& game: imported) {
		message += tr("\n%1 — %2").arg(game.info->title_id.trimmed().toUpper(), game.info->name);
	}
	if (!unmatched.isEmpty()) {
		message += tr("\nGames not found: %1").arg(unmatched.join(QStringLiteral(", ")));
	}
	if (imported.empty()) {
		QMessageBox::information(parent, tr("Import game configs"), message);
		return;
	}
	QMessageBox confirmation(QMessageBox::Question, tr("Import game configs"), message,
	                         QMessageBox::Apply | QMessageBox::Cancel, parent);
	confirmation.setTextFormat(Qt::PlainText);
	confirmation.setDefaultButton(QMessageBox::Cancel);
	if (confirmation.exec() != QMessageBox::Apply) {
		return;
	}
	for (auto& [item, info]: imported) {
		const auto game_path = info->game_path;
		delete m_custom_infos.take(game_path);
		m_custom_infos.insert(game_path, info.release());
		item->GetInfo().custom_settings = true;
		item->Update();
	}
	WriteSettings();
}

void ConfigurationListWidget::ExportGameSettings(QWidget* parent) const {
	QMap<QString, const ConfigurationItem*> games;
	for (int index = 0; index < m_ui->cfgs_list->topLevelItemCount(); ++index) {
		const auto* item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->topLevelItem(index));
		const auto& game = item->GetInfo();
		const auto  title_id = game.title_id.trimmed().toUpper();
		if (m_custom_infos.contains(game.game_path) && IsGameSettingsTitleId(title_id)) {
			games.insert(tr("%1 — %2 (%3)").arg(title_id, game.name, game.game_path), item);
		}
	}
	if (games.isEmpty()) {
		QMessageBox::information(parent, tr("Export game config"),
		                         tr("No game configs with a PPSA code were found."));
		return;
	}
	bool       accepted = false;
	const auto selected = QInputDialog::getItem(parent, tr("Export game config"), tr("Game:"),
	                                            games.keys(), 0, false, &accepted);
	if (!accepted) {
		return;
	}
	const auto& game     = games.value(selected)->GetInfo();
	const auto  title_id = game.title_id.trimmed().toUpper();
	const auto  path =
	    QFileDialog::getSaveFileName(parent, tr("Export game config"),
	                                 title_id + QStringLiteral(".json"), tr("JSON files (*.json)"));
	if (path.isEmpty()) {
		return;
	}
	const auto settings =
	    QJsonObject::fromVariantMap(m_custom_infos.value(game.game_path)->GameSettings());
	const auto data =
	    QJsonDocument(QJsonObject {{title_id, settings}}).toJson(QJsonDocument::Indented);
	QSaveFile file(path);
	if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit()) {
		QMessageBox::warning(parent, tr("Export failed"), file.errorString());
	}
}

void ConfigurationListWidget::edit_input_mapping() {
	InputMappingDialog dialog(m_global_info.host_input_mapping, m_controller_preview, this);
	if (dialog.exec() == QDialog::Accepted) {
		m_global_info.host_input_mapping = dialog.Mapping();
		WriteSettings();
	}
}

void ConfigurationListWidget::ViewTrophies() {
	auto* current = static_cast<ConfigurationItem*>(m_ui->cfgs_list->currentItem());
	auto* item    = current != nullptr ? current : m_selected_item;
	if (item == nullptr) {
		return;
	}

	const auto config = CreateConfiguration(*item);
	TrophyViewerDialog::ShowForGame(config.get(), m_runtime_directory, this);
}

void ConfigurationListWidget::ViewTrophyOverview() {
	std::vector<std::unique_ptr<Configuration>> configurations;
	std::vector<const Configuration*>            games;
	configurations.reserve(static_cast<size_t>(m_ui->cfgs_list->topLevelItemCount()));
	games.reserve(static_cast<size_t>(m_ui->cfgs_list->topLevelItemCount()));
	for (int index = 0; index < m_ui->cfgs_list->topLevelItemCount(); ++index) {
		const auto* item =
		    static_cast<const ConfigurationItem*>(m_ui->cfgs_list->topLevelItem(index));
		configurations.push_back(CreateConfiguration(*item));
		games.push_back(configurations.back().get());
	}
	TrophyViewerDialog::ShowOverview(games, m_runtime_directory, this);
}

void ConfigurationListWidget::open_game_folder() {
	auto* item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->currentItem());
	if (item == nullptr) {
		return;
	}

	const auto base       = item->GetInfo().basedir;
	const bool is_archive = GameContent::IsArchive(base);
	const QDir game_dir(is_archive ? QFileInfo(base).absolutePath() : base);
	if (!game_dir.exists()) {
		QMessageBox::warning(this, tr("Open game folder"), tr("Game folder does not exist."));
		return;
	}

	const auto open_directory = [this, game_dir] {
		if (!QDesktopServices::openUrl(QUrl::fromLocalFile(game_dir.absolutePath()))) {
			QMessageBox::warning(this, tr("Open game folder"), tr("Could not open game folder."));
		}
	};
	if (is_archive) {
		const auto path = QFileInfo(base).absoluteFilePath();
#if defined(_WIN32)
		QProcess explorer;
		explorer.setProgram("explorer.exe");
		explorer.setNativeArguments(
		    QStringLiteral("/select,\"%1\"").arg(QDir::toNativeSeparators(path)));
		if (explorer.startDetached()) {
			return;
		}
#elif defined(__APPLE__)
		if (QProcess::startDetached("/usr/bin/open", {"-R", path})) {
			return;
		}
#elif defined(__linux__)
		auto request = QDBusMessage::createMethodCall("org.freedesktop.FileManager1",
		                                              "/org/freedesktop/FileManager1",
		                                              "org.freedesktop.FileManager1", "ShowItems");
		request << QStringList {QUrl::fromLocalFile(path).toString(QUrl::FullyEncoded)}
		        << QString();
		auto* watcher = new QDBusPendingCallWatcher(
		    QDBusConnection::sessionBus().asyncCall(request, 5000), this);
		connect(watcher, &QDBusPendingCallWatcher::finished, this,
		        [open_directory](QDBusPendingCallWatcher* call) {
			        call->deleteLater();
			        if (call->isError()) {
				        open_directory();
			        }
		        });
		return;
#endif
	}
	open_directory();
}

void ConfigurationListWidget::remove_save_data() {
	auto* item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->currentItem());
	if (item == nullptr) {
		return;
	}

	const auto root = Launch::Runtime();
	const auto serial = item->GetInfo().title_id;
	QLockFile lock(root + "/.kyty-session.lock");
	if (!lock.tryLock() || Launch::SavePath(root, serial).isEmpty()) {
		QMessageBox::warning(this, tr("Save Manager"), tr("Check the title ID and close any active game first."));
		return;
	}
	const auto save_data_dirs = GetSaveDataDirs(item->GetInfo());
	if (save_data_dirs.isEmpty()) {
		QMessageBox::information(this, tr("Remove save data"),
		                         tr("No save data folder found for this game."));
		return;
	}

	const auto title =
	    !item->GetInfo().name.isEmpty() ? item->GetInfo().name : item->GetInfo().title_id;
	const auto text =
	    tr("Remove save data for \"%1\"?\n\nThis will delete:\n%2\n\nA backup of the current runtime saves will be made first.")
	        .arg(title, save_data_dirs.join(QLatin1Char('\n')));

	if (QMessageBox::Yes != QMessageBox::question(this, tr("Remove save data"), text,
	                                             QMessageBox::Yes | QMessageBox::No, QMessageBox::No)) {
		return;
	}
	const auto error = Launch::Backup(root, serial);
	if (!error.isEmpty()) {
		QMessageBox::warning(this, tr("Save Manager"), error);
		return;
	}

	QStringList failed_dirs;
	for (const auto& path: save_data_dirs) {
		QDir dir(path);
		if (dir.exists() && !dir.removeRecursively()) {
			failed_dirs.append(path);
		}
	}

	if (!failed_dirs.isEmpty()) {
		QMessageBox::warning(this, tr("Remove save data"),
		                     tr("Could not remove:\n%1").arg(failed_dirs.join(QLatin1Char('\n'))));
	}
}

void ConfigurationListWidget::compress_game() {
	auto* item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->currentItem());
	if (item == nullptr) {
		return;
	}

	const auto base    = item->GetInfo().basedir;
	const auto archive = base + QStringLiteral(".zar");
	const auto title   = tr("Compress to ZAR");
	if (QFileInfo::exists(archive)) {
		QMessageBox::warning(this, title,
		                     tr("%1 already exists.").arg(QDir::toNativeSeparators(archive)));
		return;
	}

	// Cancel through a flag, not the future, so a pack that already succeeded keeps its result.
	auto  canceled = std::make_shared<std::atomic_bool>(false);
	auto* progress = new QProgressDialog(
	    tr("Compressing %1...").arg(QDir::toNativeSeparators(base)), tr("Cancel"), 0, 1000, this);
	auto* watcher  = new QFutureWatcher<bool>(this);
	// Stay modal through finalization and fsync, which follow the last progress step.
	progress->setAutoReset(false);
	connect(progress, &QProgressDialog::canceled, this, [canceled] { *canceled = true; });
	connect(watcher, &QFutureWatcher<bool>::progressValueChanged, progress,
	        &QProgressDialog::setValue);
	connect(watcher, &QFutureWatcher<bool>::finished, this,
	        [this, progress, watcher, canceled, base, archive, title] {
		        // finished can arrive inside the modal dialog's setValue event processing.
		        progress->deleteLater();
		        watcher->deleteLater();
		        if (!watcher->result()) {
			        if (!*canceled) {
				        QMessageBox::warning(
				            this, title,
				            tr("Could not compress %1.").arg(QDir::toNativeSeparators(base)));
			        }
			        return;
		        }
		        if (QMessageBox::Yes ==
		                QMessageBox::question(this, title,
		                                      tr("Created %1.\n\nDelete the original folder %2?")
		                                          .arg(QDir::toNativeSeparators(archive),
		                                               QDir::toNativeSeparators(base)),
		                                      QMessageBox::Yes | QMessageBox::No, QMessageBox::No) &&
		            !QDir(base).removeRecursively()) {
			        QMessageBox::warning(
			            this, title, tr("Could not remove %1.").arg(QDir::toNativeSeparators(base)));
		        }
		        ScanGameDirectory();
	        });
	progress->open();
	watcher->setFuture(QtConcurrent::run(
	    [directory = GameContent::ToPath(base), path = GameContent::ToPath(archive),
	     canceled](QPromise<bool>& promise) {
		    promise.setProgressRange(0, 1000);
		    // A pack cancelled while queued must not touch a path a later pack may already own.
		    promise.addResult(
		        !*canceled &&
		        Common::PackArchive(directory, path, [&](uint64_t done, uint64_t total) {
			        promise.setProgressValue(static_cast<int>(done * 1000 / total));
			        return !*canceled;
		        }));
	    }));
}

void ConfigurationListWidget::filter_configurations(const QString& text) {
	const auto query              = text.trimmed();
	const bool has_query          = !query.isEmpty();
	bool       selection_is_shown = false;

	for (int item_index = 0; item_index < m_ui->cfgs_list->topLevelItemCount(); item_index++) {
		auto* item = m_ui->cfgs_list->topLevelItem(item_index);
		if (item == nullptr) {
			continue;
		}

		const bool match = !has_query ||
		                   item->text(GAME_NAME_COLUMN).contains(query, Qt::CaseInsensitive) ||
		                   item->text(GAME_SERIAL_COLUMN).contains(query, Qt::CaseInsensitive);
		item->setHidden(!match);
		m_ui->cfgs_grid->setRowHidden(item_index, !match);

		if (match && item == m_selected_item) {
			selection_is_shown = true;
		}
	}

	if (m_selected_item != nullptr && !selection_is_shown) {
		m_ui->cfgs_list->clearSelection();
		m_ui->cfgs_list->setCurrentItem(nullptr);
		SelectItem(nullptr);
	}
	if (CurrentView() == View::Flow && !m_ui->cfgs_list->signalsBlocked()) m_flow->Refresh();
}

void ConfigurationListWidget::RefreshFlow() {
	const auto generation = ++m_flow_generation;
	m_flow->Refresh();
	if (!m_selected_item || generation != m_flow_generation) return;
	const auto base = m_selected_item->GetInfo().basedir;
	const auto status = m_selected_item->GetStatusCombo()->currentText();
	if (m_selected_item->Offline()) {
		m_flow->SetDetails({}, status, tr("Offline"));
		return;
	}
	m_flow->SetDetails(base, status, {});
	QTimer::singleShot(350, this, [this, generation, base, status]() {
		if (generation != m_flow_generation || !m_selected_item) return;
		auto* watcher = new QFutureWatcher<QString>(this);
		connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher, generation, base, status]() {
			watcher->deleteLater();
			if (generation == m_flow_generation) m_flow->SetDetails(base, status, watcher->result());
		});
		watcher->setFuture(TrophyViewerDialog::ProgressText(*CreateConfiguration(*m_selected_item),
		                                                  m_runtime_directory));
	});
}

void ConfigurationListWidget::SelectItem(QTreeWidgetItem* witem) {
	auto* item = static_cast<ConfigurationItem*>(witem);
	if (item == nullptr) {
		m_selected_item = nullptr;
		++m_flow_generation;
		m_ui->game_views->SetBackgroundImage({});
		emit Select();
		return;
	}


	m_selected_item = item;
	if (CurrentView() == View::Flow) {
		RefreshFlow();
	} else {
		m_ui->game_views->SetBackgroundImage(item->Offline() ? QString() : item->GetInfo().basedir);
	}

	emit Select();
}

void ConfigurationListWidget::list_itemDoubleClicked(QTreeWidgetItem* witem, int /*column*/) {
	SelectItem(witem);
	if (m_run_enabled) {
		emit Run();
	}
}

static QString PlayDuration(qint64 milliseconds) {
	const qint64 minutes = milliseconds / 60000;
	if (minutes < 1) return QObject::tr("%1 sec").arg(milliseconds / 1000);
	if (minutes < 60) return QObject::tr("%1 min").arg(minutes);
	return QObject::tr("%1 hr %2 min").arg(minutes / 60).arg(minutes % 60);
}

static QString LastPlayed(const PlayStats& stats) {
	if (!stats.launches) return QObject::tr("Never");
	const auto local = QDateTime::fromMSecsSinceEpoch(stats.last);
	return QLocale().toString(local.date(), QLocale::ShortFormat) + "  " +
	       QLocale().toString(local.time(), QLocale::ShortFormat);
}

void ConfigurationListWidget::SmartCheck() {
	if (!m_selected_item) return;
	const auto config = CreateConfiguration(*m_selected_item);
	QDialog dialog(this);
	dialog.setWindowTitle(tr("Smart Launch"));
	auto* layout = new QVBoxLayout(&dialog);
	layout->setContentsMargins(20, 20, 20, 20);
	auto* text = new QLabel(tr("Checking game files and Vulkan…"));
	text->setTextFormat(Qt::PlainText);
	text->setWordWrap(true);
	text->setMinimumWidth(430);
	text->setTextInteractionFlags(Qt::TextSelectableByMouse);
	layout->addWidget(text);
	auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
	layout->addWidget(buttons);
	connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	auto* watcher = new QFutureWatcher<QJsonObject>(&dialog);
	connect(watcher, &QFutureWatcher<QJsonObject>::finished, &dialog, [watcher, text]() {
		const auto report = watcher->result();
		QStringList lines;
		if (report["ok"].toBool()) lines << tr("Launch checks passed. Gameplay compatibility is untested.");
		lines << report["errors"].toVariant().toStringList() << report["warnings"].toVariant().toStringList();
		for (const QJsonValue gpu : report["devices"].toArray()) {
			lines << gpu["name"].toString() + "  ·  Vulkan " + gpu["api"].toString() + "\n" +
			    (gpu["compatible"].toBool() ? tr("Required device features available") :
			     tr("Missing: ") + gpu["missing"].toVariant().toStringList().join(", "));
			if (!gpu["limitations"].toArray().isEmpty())
				lines.last() += tr("\nSome games may need: ") + gpu["limitations"].toVariant().toStringList().join(", ");
		}
		text->setText(lines.join("\n\n"));
	});
	watcher->setFuture(QtConcurrent::run(Launch::Check, config->basedir, config->gpu_index, config->elf));
	dialog.exec();
}

void ConfigurationListWidget::ManageSaves() {
	if (!m_selected_item) return;
	const auto& info = m_selected_item->GetInfo();
	auto title = info.title_id.isEmpty() ? QStringLiteral("UNKNOWN") : info.title_id;
	if (!m_selected_item->Offline()) {
		const auto metadata = QJsonDocument::fromJson(GameContent::ReadFile(
		    info.basedir, "sce_sys/param.json", GameContent::MaxMetadataSize)).object();
		if (!metadata.isEmpty() && metadata["titleId"].toString().isEmpty()) title = "UNKNOWN";
	}
	const auto root = Launch::Runtime();
	QLockFile lock(root + "/.kyty-session.lock");
	if (!lock.tryLock() || Launch::SavePath(root, title).isEmpty()) {
		QMessageBox::warning(this, tr("Save Manager"), tr("Check the title ID and close the running game before managing saves."));
		return;
	}
	QDialog dialog(this);
	dialog.setWindowTitle(tr("Save Manager — %1").arg(info.name));
	dialog.resize(570, 365);
	auto* layout = new QVBoxLayout(&dialog);
	layout->setContentsMargins(18, 18, 18, 18);
	layout->setSpacing(12);
	if (title == "UNKNOWN") {
		auto* warning = new QLabel(tr("Shared saves: restoring this folder may affect other games without a title ID."));
		warning->setWordWrap(true);
		layout->addWidget(warning);
	}
	auto* folder = new QComboBox;
	folder->setAccessibleName(tr("Save folder"));
	folder->setMinimumContentsLength(30);
	folder->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
	layout->addWidget(folder);
	layout->addWidget(new QLabel(tr("Backups · newest first (UTC)")));
	auto* list = new QListWidget;
	layout->addWidget(list);
	auto* status = new QLabel;
	status->setWordWrap(true);
	status->setTextFormat(Qt::PlainText);
	layout->addWidget(status);
	auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
	layout->addWidget(buttons);
	auto* browse = buttons->addButton(tr("Browse Saves"), QDialogButtonBox::ActionRole);
	auto* backup = buttons->addButton(tr("Back Up Now"), QDialogButtonBox::ActionRole);
	auto* restore = buttons->addButton(tr("Restore…"), QDialogButtonBox::ActionRole);
	const auto refresh = [&]() {
		list->clear();
		for (const auto& id : Launch::Snapshots(root, title)) {
			auto* item = new QListWidgetItem(QDateTime::fromString(id.left(23), "yyyy-MM-dd_HH-mm-ss-zzz")
			                                    .toString("dd MMM yyyy    HH:mm:ss") + "    ·    " + id.right(8), list);
			item->setData(Qt::UserRole, id);
		}
		if (list->count()) list->setCurrentRow(0);
		restore->setEnabled(list->count() > 0);
		const auto previous = folder->currentData().toString();
		folder->clear();
		for (const auto& dir : Launch::SaveFolders(root, title))
			folder->addItem(QDir::toNativeSeparators(dir), dir);
		folder->setPlaceholderText(tr("No saves for this game"));
		folder->setCurrentIndex(folder->count() ? qMax(0, folder->findData(previous)) : -1);
		folder->setEnabled(folder->count() > 0);
		browse->setEnabled(folder->count() > 0);
		status->setText(list->count() ? tr("A verified backup is made before every launch and restore.") :
		                                tr("No backups yet. Existing saves are backed up automatically before launch."));
	};
	connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	connect(browse, &QPushButton::clicked, &dialog, [&]() {
		const auto dir = folder->currentData().toString();
		if (!Launch::SaveFolders(root, title).contains(dir) ||
		    !QDesktopServices::openUrl(QUrl::fromLocalFile(dir)))
			status->setText(tr("Could not open this save folder. Check the drive and permissions."));
	});
	const auto perform = [&](QString id) {
		QProgressDialog busy(tr("Copying and verifying saves…"), {}, 0, 0, &dialog);
		busy.setCancelButton(nullptr);
		busy.setWindowModality(Qt::ApplicationModal);
		QFutureWatcher<QString> watcher;
		QEventLoop loop;
		connect(&watcher, &QFutureWatcher<QString>::finished, &loop, &QEventLoop::quit);
		watcher.setFuture(QtConcurrent::run([root, title, id]() {
			if (!id.isEmpty()) return Launch::Restore(root, title, id);
			QString created;
			const auto error = Launch::Backup(root, title, &created);
			return error.isEmpty() && created.isEmpty() ? tr("No save files found for this title.") : error;
		}));
		busy.show();
		loop.exec();
		refresh();
		status->setText(watcher.result().isEmpty() ? (id.isEmpty() ? tr("Backup verified.") : tr("Saves restored.")) : watcher.result());
	};
	connect(backup, &QPushButton::clicked, &dialog, [&]() { perform({}); });
	connect(restore, &QPushButton::clicked, &dialog, [&]() {
		if (list->currentItem() && QMessageBox::question(&dialog, tr("Restore saves"),
		    tr("Replace the saved slots with the selected backup? Current saves will be backed up first."),
		    QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes)
			perform(list->currentItem()->data(Qt::UserRole).toString());
	});
	refresh();
	dialog.exec();
}

void ConfigurationListWidget::ShowDetails() {
	auto* game = m_selected_item;
	if (!game) return;
	const auto& info = game->GetInfo();
	const auto stats = m_database.History().value(info.game_path);
	QDialog dialog(this);
	dialog.setWindowTitle(tr("Game Details"));
	dialog.resize(730, 430);
	auto* layout = new QVBoxLayout(&dialog);
	layout->setContentsMargins(24, 22, 24, 20);
	layout->setSpacing(18);
	auto* content = new QHBoxLayout;
	layout->addLayout(content, 1);
	content->setSpacing(24);
	auto* art = new QLabel;
	art->setFixedSize(224, 224);
	art->setAlignment(Qt::AlignCenter);
	auto* coverColumn = new QVBoxLayout;
	coverColumn->setSpacing(10);
	coverColumn->addWidget(art);
	content->addLayout(coverColumn);
	auto* fields = new QGridLayout;
	fields->setHorizontalSpacing(18);
	fields->setVerticalSpacing(8);
	fields->setColumnStretch(1, 1);
	content->addLayout(fields, 1);
	const auto label = [](const QString& value) {
		auto* l = new QLabel;
		l->setTextFormat(Qt::PlainText);
		l->setText(value);
		l->setWordWrap(true);
		l->setTextInteractionFlags(Qt::TextSelectableByMouse);
		return l;
	};
	auto* title = label(info.name);
	auto font = title->font();
	font.setPixelSize(23);
	font.setWeight(QFont::DemiBold);
	title->setFont(font);
	fields->addWidget(title, 0, 0, 1, 2);
	int row = 1;
	const auto field = [&](const QString& name, const QString& value) {
		auto* key = label(name);
		auto key_font = key->font();
		key_font.setWeight(QFont::DemiBold);
		key->setFont(key_font);
		fields->addWidget(key, row, 0, Qt::AlignTop);
		auto* text = label(value.isEmpty() ? QStringLiteral("—") : value);
		fields->addWidget(text, row++, 1);
		return text;
	};
	field(tr("Title ID"), info.title_id);
	field(tr("Version"), info.gameVersion);
	field(tr("Firmware"), info.firmwareVer);
	field(tr("Compatibility"), game->GetStatusCombo()->currentText());
	auto* check = new QPushButton(tr("Smart Launch"));
	check->setToolTip(tr("Check game files and GPU support without starting the game"));
	fields->addWidget(check, row - 1, 2);
	connect(check, &QPushButton::clicked, this, &ConfigurationListWidget::SmartCheck);
	auto* size = field(tr("Installed size"), game->text(GAME_SIZE_COLUMN));
	field(tr("Last played"), LastPlayed(stats));
	field(tr("Playtime"), PlayDuration(stats.milliseconds));
	field(tr("Launches"), QString::number(stats.launches));
	auto* progress = field(tr("Trophies"), game->Offline() ? tr("Offline") : tr("Loading…"));
	auto* trophies = new QPushButton(tr("View Trophies"));
	fields->addWidget(trophies, row - 1, 2);
	trophies->setEnabled(!game->Offline());
	connect(trophies, &QPushButton::clicked, this, &ConfigurationListWidget::ViewTrophies);
	if (!info.game_comment.isEmpty()) field(tr("Notes"), info.game_comment.left(240));
	const auto update = [art, game, size]() {
		art->setPixmap(game->icon(GAME_NAME_COLUMN).pixmap(224, 224));
		size->setText(game->text(GAME_SIZE_COLUMN));
	};
	update();
	connect(m_ui->cfgs_list, &QTreeWidget::itemChanged, &dialog,
	        [game, update](QTreeWidgetItem* item, int) { if (item == game) update(); });
	if (!game->Offline()) {
		auto* watcher = new QFutureWatcher<QString>(&dialog);
		connect(watcher, &QFutureWatcher<QString>::finished, &dialog, [progress, watcher]() {
			const auto text = watcher->result();
			progress->setText(text.isEmpty() ? tr("Unavailable") : text.section(' ', -1));
		});
		watcher->setFuture(TrophyViewerDialog::ProgressText(*CreateConfiguration(*game), m_runtime_directory));
	}
	auto* path = new QLineEdit(QDir::toNativeSeparators(info.basedir));
	path->setReadOnly(true);
	path->setAccessibleName(tr("Game location"));
	path->setCursorPosition(0);
	layout->addWidget(path);
	auto* actions = new QDialogButtonBox(QDialogButtonBox::Close);
	layout->addWidget(actions);
	connect(actions, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	auto* play = new QPushButton(style()->standardIcon(QStyle::SP_MediaPlay), tr("Run"));
	coverColumn->addWidget(play);
	play->setMinimumHeight(36);
	play->setDefault(true);
	play->setStyleSheet("QPushButton:enabled {background:palette(highlight);color:palette(highlighted-text);"
	                    "font-weight:600;border-radius:5px;} QPushButton:hover {border:1px solid palette(text);}");
	coverColumn->addStretch();
	play->setEnabled(m_run_enabled);
	connect(play, &QPushButton::clicked, &dialog, &QDialog::accept);
	auto* saves = actions->addButton(tr("Save Manager"), QDialogButtonBox::ActionRole);
	connect(saves, &QPushButton::clicked, this, &ConfigurationListWidget::ManageSaves);
	auto* settings = actions->addButton(tr("Game Settings"), QDialogButtonBox::ActionRole);
	settings->setEnabled(!game->IsRunning());
	connect(settings, &QPushButton::clicked, &dialog, [&dialog]() { dialog.done(2); });
	const int result = dialog.exec();
	if (result == 2) edit_configuration();
	else if (result == QDialog::Accepted && m_run_enabled && m_selected_item == game) emit Run();
}

void ConfigurationListWidget::RecentlyPlayed() {
	const auto history = m_database.History();
	QList<ConfigurationItem*> recent;
	for (int i = 0; i < m_ui->cfgs_list->topLevelItemCount(); ++i) {
		auto* game = static_cast<ConfigurationItem*>(m_ui->cfgs_list->topLevelItem(i));
		if (history.contains(game->GetInfo().game_path)) recent.append(game);
	}
	std::sort(recent.begin(), recent.end(), [&history](auto* a, auto* b) {
		return history.value(a->GetInfo().game_path).last > history.value(b->GetInfo().game_path).last;
	});
	QDialog dialog(this);
	dialog.setWindowTitle(tr("Recently Played"));
	auto* layout = new QVBoxLayout(&dialog);
	layout->setContentsMargins(18, 18, 18, 16);
	layout->setSpacing(12);
	if (recent.isEmpty()) {
		layout->addWidget(new QLabel(tr("Launch a game to see it here with your playtime.")));
		auto* close = new QDialogButtonBox(QDialogButtonBox::Close);
		connect(close, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
		layout->addWidget(close);
		dialog.exec();
		return;
	}
	dialog.resize(600, 120 + 84 * qMin(5, int(recent.size())));
	auto* list = new QListWidget;
	list->setIconSize(QSize(68, 68));
	list->setSpacing(4);
	list->setAlternatingRowColors(true);
	list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	layout->addWidget(list);
	for (auto* game : recent) {
		const auto& info = game->GetInfo();
		const auto stats = history.value(info.game_path);
		auto* row = new QListWidgetItem(game->icon(GAME_NAME_COLUMN),
		    info.name + (game->Offline() ? tr("  ·  Offline") : QString()) + "\n" +
		    LastPlayed(stats) + "    ·    " + PlayDuration(stats.milliseconds), list);
		row->setSizeHint(QSize(0, 76));
		row->setToolTip(QDir::toNativeSeparators(info.basedir));
	}
	connect(m_ui->cfgs_list, &QTreeWidget::itemChanged, &dialog, [&](QTreeWidgetItem* item, int column) {
		const auto i = recent.indexOf(static_cast<ConfigurationItem*>(item));
		if (i >= 0 && column == GAME_NAME_COLUMN) list->item(i)->setIcon(item->icon(column));
	});
	auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
	layout->addWidget(buttons);
	auto* run = buttons->addButton(tr("Run"), QDialogButtonBox::ActionRole);
	auto* details = buttons->addButton(tr("Game Details"), QDialogButtonBox::ActionRole);
	connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	connect(run, &QPushButton::clicked, &dialog, &QDialog::accept);
	connect(details, &QPushButton::clicked, &dialog, [&dialog]() { dialog.done(2); });
	const bool busy = std::any_of(recent.begin(), recent.end(), [](auto* g) { return g->IsRunning(); });
	connect(list, &QListWidget::currentRowChanged, &dialog, [run, busy, &recent](int i) {
		run->setEnabled(i >= 0 && !recent[i]->Offline() && !busy);
	});
	connect(list, &QListWidget::itemActivated, run, &QPushButton::click);
	list->setCurrentRow(0);
	const int result = dialog.exec();
	if (!result || list->currentRow() < 0) return;
	auto* selected = recent[list->currentRow()];
	m_search->clear();
	m_ui->cfgs_list->setCurrentItem(selected);
	if (result == 2) ShowDetails();
	else if (m_run_enabled && selected == m_selected_item) emit Run();
}

void ConfigurationListWidget::ShowContextMenu(QTreeWidgetItem* witem) {
	auto* item = static_cast<ConfigurationItem*>(witem);

	if (item != nullptr) {
		m_ui->cfgs_list->setCurrentItem(item);
		SelectItem(item);
	}

	QMenu      menu;
	if (item) menu.addAction(tr("Game Details…"), this, &ConfigurationListWidget::ShowDetails);
	if (item && item->Offline()) {
		menu.exec(QCursor::pos());
		return;
	}
	const auto save_data_dirs = item != nullptr ? GetSaveDataDirs(item->GetInfo()) : QStringList();

	QAction* action_run = menu.addAction(tr("Run"), this, SIGNAL(Run()));
	if (item != nullptr && item->GetInfo().activity_intent) {
		auto* action_activity = menu.addAction(
		    tr("Launch activity..."), this, [this, base = item->GetInfo().basedir]() {
			    QStringList activities;
			    for (const auto& id: Common::Trophies::LoadActivityIds(GameContent::Resolve(
			             base, GameContent::FromPath(Common::Trophies::UdsPackagePath(0))))) {
				    activities.append(QString::fromStdString(id));
			    }
			    if (activities.isEmpty()) {
				    QMessageBox::information(this, tr("Launch activity"),
					                         tr("The game lists no activities."));
				    return;
			    }
			    bool       ok       = false;
			    const auto activity = QInputDialog::getItem(
			        this, tr("Launch activity"), tr("Activity:"), activities, 0, false, &ok);
			    if (ok) {
				    emit Run(activity);
			    }
		    });
		action_activity->setDisabled(item->IsRunning() || !m_run_enabled);
	}
	QAction* action_open_folder =
	    menu.addAction(style()->standardIcon(QStyle::SP_DirOpenIcon), tr("Open game folder"), this,
	                   SLOT(open_game_folder()));
	QAction* action_view_trophies = menu.addAction(
	    style()->standardIcon(QStyle::SP_FileDialogContentsView), tr("View trophies..."));
	connect(action_view_trophies, &QAction::triggered, this,
	        &ConfigurationListWidget::ViewTrophies);
	QAction* action_patches = menu.addAction(tr("Cheats and patches (experimental)..."));
	connect(action_patches, &QAction::triggered, this,
	        [this, item = QPointer<ConfigurationItem>(item)]() {
		        if (item != nullptr) {
			        auto* dialog = new PatchesDialog(item->GetInfo(), this);
			        dialog->show();
		        }
	        });
	action_patches->setVisible(item != nullptr &&
	                           Cheats::IsSupportedTitleId(item->GetInfo().title_id));
	QAction* action_addcont = menu.addAction(
	    style()->standardIcon(QStyle::SP_DirIcon), tr("Additional Content..."));
	connect(action_addcont, &QAction::triggered, this,
	        [this, item = QPointer<ConfigurationItem>(item)]() {
		        if (item != nullptr) {
			        const auto title_id = item->GetInfo().title_id.trimmed().toUpper();
			        auto*      dialog   = new AdditionalContentDialog(
			            item->GetInfo(), m_addons_dir, m_addcont.value(title_id),
			            [this, title_id](const QStringList& entries) {
				            if (entries.isEmpty()) {
					            m_addcont.remove(title_id);
				            } else {
					            m_addcont.insert(title_id, entries);
				            }
				            WriteSettings();
			            },
			            this);
			        dialog->show();
		        }
	        });
	action_addcont->setEnabled(item != nullptr && !item->GetInfo().title_id.trimmed().isEmpty());
	QAction* action_compress =
	    menu.addAction(tr("Compress to ZAR..."), this, SLOT(compress_game()));
	QAction* action_remove_save_data =
	    menu.addAction(style()->standardIcon(QStyle::SP_DialogDiscardButton),
	                   tr("Remove save data..."), this, SLOT(remove_save_data()));
	menu.addSeparator();
	QAction* action_edit =
	    menu.addAction(style()->standardIcon(QStyle::SP_FileIcon), tr("Edit game config..."),
	                   this, SLOT(edit_configuration()));
	QAction* action_delete =
	    menu.addAction(style()->standardIcon(QStyle::SP_DialogDiscardButton),
	                   tr("Clear game config"), this, SLOT(delete_configuartion()));

	if (item == nullptr) {
		menu.addSeparator();
		/*QAction *action_global = */ menu.addAction(
		    style()->standardIcon(QStyle::SP_FileDialogDetailedView), tr("Global settings..."),
		    this, SLOT(edit_global_settings()));
	}

	if (item != nullptr) {
		action_run->setDisabled(item->IsRunning());
		const auto& base = item->GetInfo().basedir;
		action_open_folder->setDisabled(!QDir(base).exists() && !GameContent::IsArchive(base));
		action_compress->setDisabled(item->IsRunning() || !QDir(base).exists());
		action_remove_save_data->setDisabled(item->IsRunning() || save_data_dirs.isEmpty());
		action_edit->setDisabled(item->IsRunning());
		action_delete->setDisabled(item->IsRunning() || !item->GetInfo().custom_settings);
	} else {
		action_run->setDisabled(true);
		action_open_folder->setDisabled(true);
		action_view_trophies->setDisabled(true);
		action_compress->setDisabled(true);
		action_remove_save_data->setDisabled(true);
		action_edit->setDisabled(true);
		action_delete->setDisabled(true);
	}

	if (!m_run_enabled) {
		action_run->setDisabled(true);
	}

	menu.exec(QCursor::pos());
}
