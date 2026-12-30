#include "mainDialog.h"

#include "cheatFile.h"
#include "configuration.h"
#include "configurationItem.h"
#include "configurationListWidget.h"
#include "controllerPreview.h"
#include "gameContent.h"
#include "launcherTheme.h"
#include "launchServices.h"
#include <QtConcurrentRun>
#include "patchesDialog.h"
#include "titleSound.h"
#include "common/archive.h"
#include "updateChecker.h"

#include <QApplication>
#include <QAbstractButton>
#include <QAction>
#include <QActionGroup>
#include <QByteArray>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDialog>
#include <QDesktopServices>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QIODevice>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QObject>
#include <QPainter>
#include <QPixmap>
#include <QPointer>
#include <QMenuBar>
#include <QMessageBox>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QProgressDialog>
#include <QRadioButton>
#include <QRegularExpression>
#include <QSettings>
#include <QSlider>
#include <QStringList>
#include <QStatusBar>
#include <QStyle>
#include <QStyleHints>
#include <QTextStream>
#include <QToolBar>
#include <QToolButton>
#include <QTimer>
#include <QDateTime>
#include <QUuid>
#include <QTemporaryDir>
#include <QUrl>
#include <QVariant>
#include <QtCore>

#include <cstdint>
#include <filesystem>

#include "ui_main_dialog.h"

#if defined(_WIN32)
#include <windows.h> // IWYU pragma: keep
#endif

// IWYU pragma: no_include <minwindef.h>
// IWYU pragma: no_include <processthreadsapi.h>
// IWYU pragma: no_include <winbase.h>

class QWidget;

#if defined(_WIN32)
constexpr char EMULATOR_EXE[] = "kyty_emulator.exe";
#else
constexpr char EMULATOR_EXE[] = "kyty_emulator";
#endif

#if defined(__linux__)
constexpr char KYTY_BASH_FILE[] = "kyty_run.sh";
#endif
constexpr char SETTINGS_MAIN_DIALOG[]        = "MainDialog";
constexpr char SETTINGS_MAIN_LAST_GEOMETRY[] = "geometry";
constexpr char SETTINGS_MAIN_LAST_STATE[]    = "state";
constexpr char SETTINGS_CHECK_UPDATES[]      = "check_updates_on_startup";
constexpr char SETTINGS_THEME[]              = "theme";
constexpr char SETTINGS_PKG_INSTALL_PATH[]   = "pkg_install_path";

class MainDialogPrivate: public QObject {
	Q_OBJECT

public:
	explicit MainDialogPrivate(QObject* parent = nullptr): QObject(parent) {}
	~MainDialogPrivate() override;

	void Setup(MainDialog* main_dialog);
	void SaveWindowState();
	void SavePlaytime();
	void ShowAbout();
	void UpdateToolbarIcons();
	QString CreateLogFile(const Configuration& info);
	void OpenLogFolder();
	void ShowFailureDialog(int exitCode, QProcess::ExitStatus exitStatus);

	/*slots:*/

	void Update();
	void FindInterpreter();
	void Run(const QString& activity);
	void InstallPackage();

	[[nodiscard]] const QString& GetInterpreter() const { return m_interpreter; }

	static void WriteSettings(QSettings& s);
	static void ReadSettings(QSettings& s);

private:
	void BuildChrome();
	void RebuildColumnsMenu();

	static QByteArray g_last_geometry;
	static QByteArray g_last_state;
	static bool       g_check_updates_on_startup;
	static int        g_theme;
	static QString    g_pkg_install_path;

	Ui::MainDialog* m_ui             = {nullptr};
	MainDialog*     m_main_dialog    = nullptr;
	UpdateChecker*  m_update_checker = nullptr;
	ControllerPreview m_controller_preview;
	TitleSound      m_title_sound;
	QString         m_interpreter;
	QString         m_version;

	QProcess m_process;
	QLockFile m_runtime_lock{Launch::Runtime() + "/.kyty-session.lock"};
	QString  m_last_log_path;
	QElapsedTimer m_run_timer;
	QString m_session, m_session_path;
	qint64 m_started = 0;

	QPointer<ConfigurationItem> m_running_item;

	QToolBar* m_toolbar              = nullptr;
	QAction*  m_action_rescan        = nullptr;
	QAction*  m_action_global        = nullptr;
	QAction*  m_action_inputs        = nullptr;
	QAction*  m_action_run           = nullptr;
	QAction*  m_action_add_folder    = nullptr;
	QAction*  m_action_install_pkg   = nullptr;
	QAction*  m_action_edit          = nullptr;
	QAction*  m_action_details       = nullptr;
	QAction*  m_action_delete        = nullptr;
	QAction*  m_action_open_folder   = nullptr;
	QAction*  m_action_patches       = nullptr;
	QAction*  m_action_trophies      = nullptr;
	QAction*  m_action_trophy_overview = nullptr;
	QAction*  m_action_view          = nullptr;
	QAction*  m_fullscreen           = nullptr;
	bool      m_was_maximized        = false;
	bool      m_show_toolbar         = true;
	bool      m_show_status          = true;
	QAction*  m_action_updates       = nullptr;
	QAction*  m_action_check_startup = nullptr;
	QMenu*    m_menu_columns         = nullptr;
	QLabel*   m_status_games         = nullptr;
	QLabel*   m_status_emulator      = nullptr;
};

QByteArray MainDialogPrivate::g_last_geometry;
QByteArray MainDialogPrivate::g_last_state;
bool       MainDialogPrivate::g_check_updates_on_startup = false;
int        MainDialogPrivate::g_theme                    = 0;
QString    MainDialogPrivate::g_pkg_install_path;

MainDialog::MainDialog(QWidget* parent): QMainWindow(parent), m_p(new MainDialogPrivate(this)) {
	m_p->Setup(this);
}

MainDialogPrivate::~MainDialogPrivate() {
	m_process.disconnect(this);
	delete m_ui;
}

void MainDialogPrivate::Setup(MainDialog* main_dialog) {
	m_ui = new Ui::MainDialog;
	m_ui->setupUi(main_dialog);
	m_ui->widget->SetControllerPreview(&m_controller_preview);

	m_main_dialog    = main_dialog;
	m_update_checker = new UpdateChecker(main_dialog);

	BuildChrome();
	connect(m_ui->widget, &ConfigurationListWidget::Scanning, this, [this](bool active) {
		m_action_rescan->setEnabled(!active);
		m_action_rescan->setIconText(active ? tr("Scanning…") : tr("Rescan"));
	});
	m_action_updates->setVisible(UpdateChecker::IsSupported());
	m_action_check_startup->setVisible(UpdateChecker::IsSupported());

	connect(main_dialog, &MainDialog::Start, this, &MainDialogPrivate::FindInterpreter,
	        Qt::QueuedConnection);
	connect(m_ui->widget, &ConfigurationListWidget::Select, this, [this]() {
		Update();
		const auto* item = m_ui->widget->GetSelectedItem();
		m_title_sound.SetTitle(m_process.state() == QProcess::NotRunning && item != nullptr && !item->Offline()
		                           ? item->GetInfo().basedir
		                           : QString());
	});
	connect(m_ui->widget, &ConfigurationListWidget::PreviewControllerColor, this,
	        [this](const QString& color) {
		        if (m_process.state() == QProcess::NotRunning) {
			        m_controller_preview.SetColor(color);
		        }
	        });
	connect(m_ui->widget, &ConfigurationListWidget::Run, this, &MainDialogPrivate::Run);

	connect(m_update_checker, &UpdateChecker::CheckingChanged, m_action_updates,
	        &QAction::setDisabled);
	auto* save_timer = new QTimer(this);
	save_timer->setSingleShot(true);
	connect(save_timer, &QTimer::timeout, this, &MainDialogPrivate::SaveWindowState);
	connect(main_dialog, &MainDialog::Resize, this, [save_timer]() { save_timer->start(400); });

	connect(m_update_checker, &UpdateChecker::InstallingChanged, this, &MainDialogPrivate::Update);
	connect(m_update_checker, &UpdateChecker::InstallingChanged, m_action_updates,
	        &QAction::setDisabled);

	auto* checkpoint = new QTimer(this);
	connect(checkpoint, &QTimer::timeout, this, &MainDialogPrivate::SavePlaytime);
	connect(&m_process, &QProcess::started, this, [this, checkpoint]() {
		if (!m_running_item) return;
		m_session = QUuid::createUuid().toString();
		m_session_path = m_running_item->GetInfo().game_path;
		m_started = QDateTime::currentMSecsSinceEpoch();
		m_run_timer.start();
		checkpoint->start(30000);
	});
	connect(&m_process,
	        static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
	        this, [this, checkpoint](int exitCode, QProcess::ExitStatus exitStatus) {
		        checkpoint->stop();
		        m_runtime_lock.unlock();
		        const bool failed =
		            (exitStatus == QProcess::CrashExit || exitCode != 0);
		        if (!failed || m_run_timer.elapsed() >= 30000) SavePlaytime();
		        m_session.clear();
		        QPointer<ConfigurationItem> finished_item = m_running_item;
		        if (m_running_item != nullptr) {
			        m_running_item->SetRunning(false);
		        }
		        Update();
		        if (failed && finished_item != nullptr) {
			        ShowFailureDialog(exitCode, exitStatus);
		        }
	        });
	connect(&m_process, &QProcess::stateChanged, this, [this](QProcess::ProcessState state) {
		m_update_checker->SetGameRunning(state != QProcess::NotRunning);
		if (state == QProcess::NotRunning) {
			if (m_running_item != nullptr) {
				m_running_item->SetRunning(false);
			}
			Update();
		}
	});

	m_main_dialog->restoreGeometry(g_last_geometry);
	m_main_dialog->restoreState(g_last_state);

	Update();
}

void MainDialogPrivate::BuildChrome() {
	auto* window = m_main_dialog;
	auto* menu_bar = window->menuBar();
	menu_bar->setNativeMenuBar(false);
	menu_bar->setVisible(true);

	m_action_run = new QAction(window->style()->standardIcon(QStyle::SP_MediaPlay),
	                           tr("&Run"), window);
	m_action_run->setShortcut(QKeySequence(QStringLiteral("Ctrl+R")));
	m_action_run->setStatusTip(tr("Run the selected game"));
	connect(m_action_run, &QAction::triggered, this, [this]() { Run({}); });

	auto* action_add_folder = new QAction(
	    QIcon(QStringLiteral(":/icons/folder.svg")), tr("Add Game &Folder..."), window);
	action_add_folder->setShortcut(QKeySequence::Open);
	action_add_folder->setStatusTip(tr("Manage game folders in global settings"));
	connect(action_add_folder, &QAction::triggered, m_ui->widget,
	        &ConfigurationListWidget::edit_global_settings);
	m_action_add_folder = action_add_folder;

	m_action_install_pkg = new QAction(
	    QIcon(QStringLiteral(":/icons/package.svg")), tr("&Install Package (.pkg)..."), window);
	m_action_install_pkg->setStatusTip(tr("Install a PS4/PS5 .pkg package and add it to the game list"));
	connect(m_action_install_pkg, &QAction::triggered, this, &MainDialogPrivate::InstallPackage);

	auto* action_rescan = new QAction(QIcon(QStringLiteral(":/icons/refresh.svg")),
	                                  tr("&Rescan Game List"), window);
	action_rescan->setShortcuts(QKeySequence::Refresh);
	action_rescan->setStatusTip(tr("Rescan game folders for new games"));
	connect(action_rescan, &QAction::triggered, m_ui->widget,
	        &ConfigurationListWidget::ScanGameDirectory);
	m_action_rescan = action_rescan;

	auto* action_exit = new QAction(tr("E&xit"), window);
	action_exit->setShortcut(QKeySequence::Quit);
	action_exit->setStatusTip(tr("Quit the launcher"));
	connect(action_exit, &QAction::triggered, window, &QWidget::close);

	m_action_edit = new QAction(QIcon(QStringLiteral(":/icons/edit-configuration.svg")),
	                            tr("&Edit Game Settings..."), window);
	m_action_edit->setStatusTip(tr("Edit the selected game's settings"));
	connect(m_action_edit, &QAction::triggered, m_ui->widget,
	        &ConfigurationListWidget::edit_configuration);

	m_action_delete = new QAction(QIcon(QStringLiteral(":/icons/remove-configuration.svg")),
	                              tr("&Clear Custom Settings"), window);
	m_action_delete->setShortcut(QKeySequence::Delete);
	m_action_delete->setStatusTip(tr("Clear the selected game's custom settings"));
	connect(m_action_delete, &QAction::triggered, m_ui->widget,
	        &ConfigurationListWidget::delete_configuartion);

	m_action_open_folder =
	    new QAction(window->style()->standardIcon(QStyle::SP_DirOpenIcon),
	                tr("&Open Game Folder"), window);
	m_action_open_folder->setStatusTip(tr("Open the selected game's folder"));
	connect(m_action_open_folder, &QAction::triggered, m_ui->widget,
	        &ConfigurationListWidget::open_game_folder);

	m_action_trophies = new QAction(
	    QIcon(QStringLiteral(":/icons/trophy.svg")),
	    tr("&Selected Game"), window);
	m_action_trophies->setStatusTip(tr("View the selected game's trophies"));
	connect(m_action_trophies, &QAction::triggered, m_ui->widget,
	        &ConfigurationListWidget::ViewTrophies);

	auto* action_trophy_overview = new QAction(
	    QIcon(QStringLiteral(":/icons/trophy.svg")),
	    tr("&All Games"), window);
	action_trophy_overview->setStatusTip(tr("View trophies across all games"));
	connect(action_trophy_overview, &QAction::triggered, m_ui->widget,
	        &ConfigurationListWidget::ViewTrophyOverview);
	m_action_trophy_overview = action_trophy_overview;

	m_action_patches = new QAction(tr("&Cheats (experimental)..."), window);
	m_action_patches->setStatusTip(tr("Edit cheats for the selected game"));
	connect(m_action_patches, &QAction::triggered, m_ui->widget,
	        &ConfigurationListWidget::EditPatches);

	auto* action_global = new QAction(QIcon(QStringLiteral(":/icons/global-settings.svg")),
	                                  tr("&Global Settings..."), window);
	action_global->setStatusTip(tr("Edit global settings and game folders"));
	connect(action_global, &QAction::triggered, m_ui->widget,
	        &ConfigurationListWidget::edit_global_settings);

	auto* action_inputs = new QAction(QIcon(QStringLiteral(":/icons/input-mapping.svg")),
	                                  tr("&Controls..."), window);
	action_inputs->setStatusTip(tr("Edit the global input mapping"));
	connect(action_inputs, &QAction::triggered, m_ui->widget,
	        &ConfigurationListWidget::edit_input_mapping);
	m_action_global = action_global;
	m_action_inputs = action_inputs;

	auto* action_find = new QAction(tr("&Find Game"), window);
	action_find->setShortcut(QKeySequence::Find);
	action_find->setStatusTip(tr("Search the game list"));
	connect(action_find, &QAction::triggered, this,
	        [this]() {
		        if (m_fullscreen->isChecked()) m_fullscreen->setChecked(false);
		        m_toolbar->show();
		        auto* search = m_ui->widget->SearchField();
		        search->setFocus(Qt::ShortcutFocusReason);
		        search->selectAll();
	        });

	m_action_check_startup =
	    new QAction(tr("Check for updates on startup"), window);
	m_action_check_startup->setCheckable(true);
	m_action_check_startup->setChecked(g_check_updates_on_startup);
	connect(m_action_check_startup, &QAction::toggled, this, [this](bool checked) {
		g_check_updates_on_startup = checked;
		m_ui->widget->WriteSettings();
	});

	m_action_updates = new QAction(tr("Check for &Updates"), window);
	m_action_updates->setStatusTip(tr("Check for launcher updates"));
	connect(m_action_updates, &QAction::triggered, this,
	        [this]() { m_update_checker->Check(true); });

	auto* action_about = new QAction(tr("&About KytyPS5"), window);
	connect(action_about, &QAction::triggered, this, &MainDialogPrivate::ShowAbout);

	auto* action_about_qt = new QAction(tr("About &Qt"), window);
	connect(action_about_qt, &QAction::triggered, window,
	        [window]() { QMessageBox::aboutQt(window); });

	auto* menu_file = window->menuBar()->addMenu(tr("&Library"));
	auto* recent = menu_file->addAction(tr("&Recently Played…"), m_ui->widget,
	                                    &ConfigurationListWidget::RecentlyPlayed);
	recent->setShortcut(QKeySequence(QStringLiteral("Ctrl+J")));
	window->addAction(recent);
	menu_file->addSeparator();
	menu_file->addAction(action_add_folder);
	menu_file->addAction(m_action_install_pkg);
	menu_file->addAction(action_rescan);
	menu_file->addSeparator();
	menu_file->addAction(action_exit);

	auto* menu_game = window->menuBar()->addMenu(tr("&Game"));
	menu_game->addAction(m_action_run);
	m_action_details = menu_game->addAction(tr("Game &Details…"), m_ui->widget,
	                                        &ConfigurationListWidget::ShowDetails);
	m_action_details->setShortcut(QKeySequence(QStringLiteral("Ctrl+I")));
	window->addAction(m_action_details);
	menu_game->addSeparator();
	menu_game->addAction(m_action_open_folder);
	menu_game->addAction(m_action_patches);
	menu_game->addSeparator();
	menu_game->addAction(m_action_edit);
	menu_game->addAction(m_action_delete);
	auto* action_log_folder =
	    new QAction(window->style()->standardIcon(QStyle::SP_DirIcon), tr("Open Log &Folder"), window);
	action_log_folder->setStatusTip(tr("Open the folder with per-game emulator logs"));
	connect(action_log_folder, &QAction::triggered, this,
	        &MainDialogPrivate::OpenLogFolder);
	auto* menu_tools = window->menuBar()->addMenu(tr("&Settings"));
	menu_tools->addAction(action_global);
	menu_tools->addAction(action_inputs);

	auto* action_pkg_folder = new QAction(tr("Set Package Install &Folder..."), window);
	action_pkg_folder->setStatusTip(
	    tr("Choose where installed packages are extracted and added from"));
	connect(action_pkg_folder, &QAction::triggered, this, [this]() {
		const auto dir = QFileDialog::getExistingDirectory(
		    m_main_dialog, tr("Select package install folder"),
		    g_pkg_install_path.isEmpty() ? QDir::homePath() : g_pkg_install_path);
		if (!dir.isEmpty()) {
			g_pkg_install_path = dir;
			m_ui->widget->WriteSettings();
		}
	});
	menu_file->insertAction(action_rescan, action_pkg_folder);

	auto* menu_view = window->menuBar()->addMenu(tr("&View"));
	menu_view->addAction(action_find);
	menu_view->addSeparator();

	auto* menu_theme = menu_view->addMenu(tr("&Theme"));
	auto* theme_group = new QActionGroup(window);
	theme_group->setExclusive(true);
	const auto add_theme_action = [&](const QString& text, LauncherTheme::Theme theme) {
		auto* action = menu_theme->addAction(text);
		action->setCheckable(true);
		action->setActionGroup(theme_group);
		action->setChecked(g_theme == static_cast<int>(theme));
		connect(action, &QAction::triggered, this, [this, theme] {
			g_theme = static_cast<int>(theme);
			LauncherTheme::ApplyTheme(theme);
			m_ui->widget->WriteSettings();
		});
	};
	add_theme_action(tr("&System"), LauncherTheme::Theme::System);
	add_theme_action(tr("&Light"), LauncherTheme::Theme::Light);
	add_theme_action(tr("&Dark"), LauncherTheme::Theme::Dark);

	m_menu_columns = menu_view->addMenu(tr("&Columns"));
	connect(m_menu_columns, &QMenu::aboutToShow, this,
	        &MainDialogPrivate::RebuildColumnsMenu);

	auto* menu_help = window->menuBar()->addMenu(tr("&Help"));
	menu_help->addAction(action_log_folder);
	menu_help->addSeparator();
	menu_help->addAction(m_action_updates);
	menu_help->addAction(m_action_check_startup);
	menu_help->addSeparator();
	menu_help->addAction(action_about);
	menu_help->addAction(action_about_qt);

	m_toolbar = window->addToolBar(tr("Library Toolbar"));
	m_toolbar->setObjectName(QStringLiteral("library_toolbar"));
	m_toolbar->setMovable(false);
	m_toolbar->setFloatable(false);
	m_toolbar->setIconSize(QSize(20, 20));
	m_action_install_pkg->setIconText(tr("Install PKG"));
	action_rescan->setIconText(tr("Rescan"));
	action_global->setIconText(tr("Global Settings"));
	action_inputs->setIconText(tr("Controls"));
	m_action_edit->setIconText(tr("Game Settings"));
	m_toolbar->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
	m_toolbar->addAction(m_action_run);
	auto* game_separator = m_toolbar->addSeparator();
	m_toolbar->addAction(m_action_install_pkg);
	auto* trophy_menu = new QMenu(tr("Trophies"), window);
	trophy_menu->addAction(m_action_trophies);
	trophy_menu->addAction(action_trophy_overview);
	auto* trophy_action = trophy_menu->menuAction();
	m_toolbar->addAction(trophy_action);
	auto* trophy_button = qobject_cast<QToolButton*>(m_toolbar->widgetForAction(trophy_action));
	trophy_button->setPopupMode(QToolButton::InstantPopup);
	connect(action_trophy_overview, &QAction::changed, trophy_menu, [trophy_menu, action_trophy_overview]() {
		trophy_menu->setIcon(action_trophy_overview->icon());
	});

	auto* settings_separator = m_toolbar->addSeparator();
	auto* spacer = new QWidget(m_toolbar);
	spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
	auto* spacer_action = m_toolbar->addWidget(spacer);
	m_toolbar->addWidget(m_ui->widget->SearchField());
	m_toolbar->addSeparator();
	using View = ConfigurationListWidget::View;
	auto* layouts = new QMenu(tr("View"), window);
	m_action_view = layouts->menuAction();
	m_action_view->setToolTip(tr("Choose List, Grid or Cover Flow"));
	m_toolbar->addAction(m_action_view);
	qobject_cast<QToolButton*>(m_toolbar->widgetForAction(m_action_view))->setPopupMode(
	    QToolButton::InstantPopup);

	auto* grid_size_slider = new QSlider(Qt::Horizontal, window);
	grid_size_slider->setObjectName(QStringLiteral("grid_size_slider"));
	grid_size_slider->setToolTip(tr("Game image size"));
	grid_size_slider->setAccessibleName(tr("Game image size"));
	grid_size_slider->setMinimum(128);
	grid_size_slider->setMaximum(320);
	grid_size_slider->setSingleStep(16);
	grid_size_slider->setPageStep(32);
	grid_size_slider->setValue(m_ui->widget->GridIconWidth());
	connect(grid_size_slider, &QSlider::valueChanged, m_ui->widget,
	        &ConfigurationListWidget::SetGridSize);
	connect(grid_size_slider, &QSlider::sliderReleased, m_ui->widget,
	        &ConfigurationListWidget::WriteSettings);
	grid_size_slider->setFixedWidth(100);
	auto* grid_slider_action = m_toolbar->addWidget(grid_size_slider);
	// Keep text labels and search visible even when the window is narrow.
	auto* more = new QMenu(tr("More"), window);
	more->addAction(m_action_edit);
	more->addAction(action_rescan);
	more->addSeparator();
	more->addAction(action_inputs);
	more->addAction(action_global);
	auto* more_action = more->menuAction();
	m_toolbar->insertAction(spacer_action, more_action);
	qobject_cast<QToolButton*>(m_toolbar->widgetForAction(more_action))->setPopupMode(
	    QToolButton::InstantPopup);
	const auto fit_toolbar = [=, this]() {
		const int width = window->width();
		const bool spacious = width >= 1400;
		const bool compact = width < 910;
		const auto style = width < 1090 ? Qt::ToolButtonTextOnly : Qt::ToolButtonTextBesideIcon;
		m_toolbar->setToolButtonStyle(style);
		// Keep one density for the whole row. Reapply the style only on a
		// breakpoint change, never on each pixel of a window drag.
		if (m_toolbar->property("spacious").toBool() != spacious) {
			m_toolbar->setProperty("spacious", spacious);
			m_toolbar->setIconSize(spacious ? QSize(24, 24) : QSize(20, 20));
			auto* search = m_ui->widget->SearchField();
			search->setMinimumWidth(spacious ? 220 : 140);
			search->setMaximumWidth(spacious ? 360 : 320);
			for (auto* widget: m_toolbar->findChildren<QWidget*>()) {
				widget->style()->unpolish(widget);
				widget->style()->polish(widget);
				widget->updateGeometry();
			}
			UpdateToolbarIcons();
		}
		if (compact && m_toolbar->actions().contains(action_rescan)) {
			for (auto* action: {action_rescan, m_action_edit, action_inputs, action_global}) {
				m_toolbar->removeAction(action);
			}
		} else if (!compact && !m_toolbar->actions().contains(action_rescan)) {
			m_toolbar->insertAction(game_separator, m_action_edit);
			m_toolbar->insertAction(trophy_action, action_rescan);
			m_toolbar->insertAction(spacer_action, action_inputs);
			m_toolbar->insertAction(spacer_action, action_global);
		}
		settings_separator->setVisible(!compact);
		more_action->setVisible(compact);
	};
	connect(window, &MainDialog::Resize, this, fit_toolbar);
	fit_toolbar();
	auto* modes = new QActionGroup(window);
	modes->setExclusive(true);
	menu_view->addSeparator();
	const auto add_view = [&](const QString& text, View mode, Qt::Key key) {
		auto* action = layouts->addAction(text);
		action->setActionGroup(modes);
		action->setCheckable(true);
		action->setShortcut(QKeySequence(Qt::ControlModifier | key));
		menu_view->addAction(action);
		window->addAction(action);
		if (m_ui->widget->CurrentView() == mode) {
			action->setChecked(true);
			m_action_view->setIconText(text);
		}
		connect(action, &QAction::triggered, this, [this, mode, text, grid_slider_action]() {
			if (mode != View::Flow && m_fullscreen->isChecked()) m_fullscreen->setChecked(false);
			m_ui->widget->SetView(mode);
			m_action_view->setIconText(text);
			grid_slider_action->setVisible(mode == View::Grid);
			m_ui->widget->WriteSettings();
		});
		return action;
	};
	add_view(tr("List"), View::List, Qt::Key_1);
	add_view(tr("Grid"), View::Grid, Qt::Key_2);
	auto* flow = add_view(tr("Cover Flow"), View::Flow, Qt::Key_3);
	auto* start_menu = menu_view->addMenu(tr("Cover Flow Start Position"));
	layouts->addSeparator();
	layouts->addMenu(start_menu);
	auto* positions = new QActionGroup(start_menu);
	for (bool last : {true, false}) {
		auto* position = start_menu->addAction(last ? tr("Last Played Game") : tr("First Game in List"));
		position->setActionGroup(positions);
		position->setCheckable(true);
		position->setChecked(m_ui->widget->StartAtLastPlayed() == last);
		connect(position, &QAction::triggered, this, [this, last]() {
			m_ui->widget->SetStartAtLastPlayed(last);
		});
	}
	grid_slider_action->setVisible(m_ui->widget->CurrentView() == View::Grid);
	m_fullscreen = menu_view->addAction(tr("Fullscreen Cover Flow"));
	m_fullscreen->setCheckable(true);
	m_fullscreen->setShortcut(QKeySequence(Qt::Key_F11));
	window->addAction(m_fullscreen);
	connect(m_ui->widget, &ConfigurationListWidget::ToggleFullscreen, m_fullscreen, &QAction::toggle);
	auto* exit_fullscreen = new QAction(window);
	exit_fullscreen->setShortcut(QKeySequence(Qt::Key_Escape));
	exit_fullscreen->setEnabled(false);
	window->addAction(exit_fullscreen);
	connect(exit_fullscreen, &QAction::triggered, this, [this]() { m_fullscreen->setChecked(false); });
	connect(m_fullscreen, &QAction::toggled, this, [this, window, flow, exit_fullscreen](bool enabled) {
		exit_fullscreen->setEnabled(enabled);
		m_ui->widget->SetFullscreenMargins(enabled);
		if (enabled) {
			m_was_maximized = window->isMaximized();
			m_show_toolbar = m_toolbar->isVisible();
			m_show_status = window->statusBar()->isVisible();
			flow->trigger();
			window->menuBar()->hide();
			m_toolbar->hide();
			window->statusBar()->hide();
			window->showFullScreen();
		} else {
			if (m_was_maximized) window->showMaximized();
			else window->showNormal();
			window->menuBar()->show();
			m_toolbar->setVisible(m_show_toolbar);
			window->statusBar()->setVisible(m_show_status);
		}
	});
	connect(grid_size_slider, &QSlider::valueChanged, this, [this, grid_size_slider]() {
		if (!grid_size_slider->isSliderDown()) m_ui->widget->WriteSettings();
	});

	UpdateToolbarIcons();

	menu_view->addSeparator();
	// The trophy menu remains accessible if the toolbar is hidden.
	connect(menu_view, &QMenu::aboutToShow, this, [this, menu_view, trophy_action]() {
		if (m_toolbar->isVisible()) menu_view->removeAction(trophy_action);
		else menu_view->insertAction(m_toolbar->toggleViewAction(), trophy_action);
	});
	menu_view->addAction(m_toolbar->toggleViewAction());

	m_status_games    = new QLabel(window);
	m_status_games->setTextFormat(Qt::RichText);
	m_status_games->setAlignment(Qt::AlignVCenter);
	m_status_games->setTextInteractionFlags(Qt::TextSelectableByMouse);
	m_status_emulator = new QLabel(window);
	m_status_emulator->setAlignment(Qt::AlignVCenter);
	m_status_emulator->setTextInteractionFlags(Qt::TextSelectableByMouse);
	window->statusBar()->addWidget(m_status_games, 1);
	window->statusBar()->addPermanentWidget(m_status_emulator);

	auto* action_status_bar = new QAction(tr("Status Bar"), window);
	action_status_bar->setCheckable(true);
	action_status_bar->setChecked(true);
	connect(action_status_bar, &QAction::toggled, window->statusBar(), &QWidget::setVisible);
	menu_view->addAction(action_status_bar);
}

void MainDialogPrivate::SavePlaytime() {
	if (!m_session.isEmpty())
		m_ui->widget->Database().Record(m_session, m_session_path, m_started, m_run_timer.elapsed());
}

void MainDialogPrivate::SaveWindowState() {
	if (m_fullscreen && m_fullscreen->isChecked()) return;
	g_last_geometry = m_main_dialog->saveGeometry();
	g_last_state    = m_main_dialog->saveState();
	m_ui->widget->WriteSettings();
}

void MainDialogPrivate::UpdateToolbarIcons() {
	if (m_toolbar == nullptr) {
		return;
	}
	const auto color = m_main_dialog->palette().color(QPalette::Window).lightness() < 128
	                       ? QColor(Qt::white)
	                       : QColor(Qt::black);
	const qreal dpr        = m_main_dialog->devicePixelRatioF();
	const QSize icon_size  = m_toolbar->iconSize();
	const auto  tinted     = [&](const QString& resource) {
        auto pixmap = QIcon(resource).pixmap(icon_size, dpr);
        QPainter painter(&pixmap);
        painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
        painter.fillRect(pixmap.rect(), color);
        return QIcon(pixmap);
	};
	const auto tinted_icon = [&](const QIcon& source) {
        auto pixmap = source.pixmap(icon_size, dpr);
        QPainter painter(&pixmap);
        painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
        painter.fillRect(pixmap.rect(), color);
        return QIcon(pixmap);
	};

	if (m_action_run != nullptr) {
		m_action_run->setIcon(tinted_icon(
		    m_main_dialog->style()->standardIcon(QStyle::SP_MediaPlay)));
	}
	if (m_action_add_folder != nullptr) {
		m_action_add_folder->setIcon(tinted(QStringLiteral(":/icons/folder.svg")));
	}
	if (m_action_install_pkg != nullptr) {
		m_action_install_pkg->setIcon(tinted(QStringLiteral(":/icons/package.svg")));
	}

	if (m_action_rescan != nullptr) {
		m_action_rescan->setIcon(tinted(QStringLiteral(":/icons/refresh.svg")));
	}
	if (m_action_global != nullptr) {
		m_action_global->setIcon(tinted(QStringLiteral(":/icons/global-settings.svg")));
	}
	if (m_action_inputs != nullptr) {
		m_action_inputs->setIcon(tinted(QStringLiteral(":/icons/input-mapping.svg")));
	}
	if (m_action_edit != nullptr) {
		m_action_edit->setIcon(tinted(QStringLiteral(":/icons/edit-configuration.svg")));
	}
	if (m_action_delete != nullptr) {
		m_action_delete->setIcon(tinted(QStringLiteral(":/icons/remove-configuration.svg")));
	}
	if (m_action_trophies != nullptr) {
		m_action_trophies->setIcon(tinted(QStringLiteral(":/icons/trophy.svg")));
	}
	if (m_action_trophy_overview != nullptr) {
		m_action_trophy_overview->setIcon(tinted(QStringLiteral(":/icons/trophy.svg")));
	}
	if (m_action_view != nullptr) {
		m_action_view->setIcon(tinted(QStringLiteral(":/icons/grid-view.svg")));
	}
}

void MainDialogPrivate::RebuildColumnsMenu() {
	m_menu_columns->clear();
	const int count = m_ui->widget->GetColumnCount();
	for (int section = 0; section < count; section++) {
		auto* action = m_menu_columns->addAction(m_ui->widget->GetColumnTitle(section));
		action->setCheckable(true);
		action->setChecked(m_ui->widget->IsColumnVisible(section));
		connect(action, &QAction::toggled, this, [this, section](bool visible) {
			m_ui->widget->SetColumnVisible(section, visible);
			m_ui->widget->WriteSettings();
		});
	}
}

void MainDialogPrivate::ShowAbout() {
	const QString version = m_version.isEmpty() ? tr("unknown") : m_version;
	QMessageBox::about(m_main_dialog, tr("About KytyPS5"),
	                   tr("<h3>KytyPS5 Launcher</h3>"
	                      "<p>Version: %1</p>"
	                      "<p>A free and open-source PlayStation 5 emulator.</p>"
	                      "<p>Not affiliated with Sony Interactive Entertainment.</p>")
	                       .arg(version));
}

void MainDialogPrivate::FindInterpreter() {
	UpdateChecker::ShowPreviousResult(m_main_dialog);
	QDir search_dir(QApplication::applicationDirPath());
	m_interpreter = search_dir.absoluteFilePath(EMULATOR_EXE);

	if (!QFile::exists(m_interpreter)) {
		search_dir.cdUp();
		m_interpreter = search_dir.absoluteFilePath(EMULATOR_EXE);
	}

	bool found = QFile::exists(m_interpreter);
	m_ui->widget->SetRuntimeDirectory(QFileInfo(m_interpreter).absolutePath());

	if (found) {
		m_status_emulator->setText(tr("Emulator: ") + m_interpreter);

		auto* test = new QProcess(this);
		test->setProgram(m_interpreter);
		connect(test, &QProcess::finished, this, [this, test]() {
			test->deleteLater();
			const auto output = QString::fromLocal8Bit(test->readAllStandardOutput());
			const auto lines = output.split(QRegularExpression("[\r\n]"), Qt::SkipEmptyParts);
			if (lines.count() < 2) return;
			m_version = lines.at(0).startsWith("exe_name") ? lines.at(1) : lines.at(0);
			QString ver_short = m_version;
			const QRegularExpression ver_re(QStringLiteral("ver\\s*=\\s*([^,]+)"));
			const auto ver_match = ver_re.match(m_version);
			if (ver_match.hasMatch()) {
				ver_short = ver_match.captured(1).trimmed();
			}
			m_status_emulator->setText(tr("Version: %1").arg(ver_short));
			m_status_emulator->setToolTip(m_interpreter + QStringLiteral("\n") + m_version);
		});
		connect(test, &QProcess::errorOccurred, this, [this, test](QProcess::ProcessError error) {
			m_status_emulator->setText(tr("Emulator check failed: %1").arg(test->errorString()));
			if (error == QProcess::FailedToStart) test->deleteLater();
		});
		QTimer::singleShot(10000, test, &QProcess::kill);
		test->start();
	}

	if (!found) {
		QMessageBox::critical(m_main_dialog, tr("Error"), tr("Can't find emulator"));
		QApplication::quit();
		return;
	}

	// Prompt for a game folder when none are configured, but keep the launcher
	// open if the user dismisses the dialog (quitting here can segfault during
	// nested modal shutdown / background compatibility load).
	m_ui->widget->EnsureGameDirectory();

	Update();
	if (g_check_updates_on_startup) {
		m_update_checker->Check(false);
	}
}

static void AddFlag(QStringList& args, bool enabled, const char* name) {
	if (enabled) {
		args << name;
	}
}

static QStringList CreateEmulatorArgs(const Configuration& info) {
	QStringList args;
	auto        r = info.screen_resolution.split('x');

	if (r.size() != 2) {
		return {};
	}

	args << "--screen-width" << r.at(0);
	args << "--screen-height" << r.at(1);
	args << "--user-name" << info.user_name;
	args << "--user-id" << QString::number(info.user_id);
	if (!info.audio_input_device.isEmpty()) {
		args << "--mic" << info.audio_input_device;
	}
	AddFlag(args, info.audio_3d_enabled, "--audio-3d");
	args << "--audio-output" << EnumToText(info.audio_output);
	if (!info.controller.color.isEmpty()) {
		args << "--controller-color" << info.controller.color;
	}
	args << "--controller-volume" << QString::number(info.controller.speaker_volume);
	args << "--controller-vibration" << QString::number(info.controller.vibration_intensity);
	args << "--keyboard-player" << QString::number(info.controller.keyboard_player);
	args << "--present-mode" << EnumToText(info.present_mode);
	if (info.gpu_index >= 0) {
		args << "--gpu" << QString::number(info.gpu_index);
	}
	AddFlag(args, info.fullscreen_enabled, "--fullscreen");
	AddFlag(args, info.hdr_enabled, "--hdr");
	AddFlag(args, info.hide_cursor_enabled, "--hide-cursor");
	AddFlag(args, info.readback_linear_images, "--readback-linear-images");
	AddFlag(args, info.readback_tiled_images, "--readback-tiled-images");
	AddFlag(args, info.readback_storage_images, "--readback-storage-images");
	AddFlag(args, info.sync_raw_image_buffers, "--sync-raw-image-buffers");
	args << "--flush-draws" << QString::number(info.flush_draws);
	AddFlag(args, !info.trophy_enabled, "--no-trophy-notifications");
	args << "--trophy-duration" << QString::number(info.trophy_duration_seconds);
	AddFlag(args, info.perf_overlay_enabled, "--perf-overlay");
	AddFlag(args, info.skip_notice_screen, "--skip-notice-screen");
	if (!info.launch_activity.isEmpty()) {
		args << "--launch-activity" << info.launch_activity;
	}
	AddFlag(args, info.network_connected, "--network-connected");
	AddFlag(args, info.psn_emulation_enabled, "--emulate-psn");
	AddFlag(args, info.tessellation_enabled, "--tessellation");
	AddFlag(args, info.occlusion_queries_enabled, "--occlusion-queries");
	AddFlag(args, info.relaxed_shader_float, "--relaxed-shader-float");
	AddFlag(args, info.native_rt, "--native-rt");
	AddFlag(args, info.shader_cache_enabled, "--shader-cache");
	args << "--vblank-frequency" << QString::number(info.vblank_frequency);
	args << "--console-language" << QString::number(info.console_language);
	AddFlag(args, info.vulkan_validation_enabled, "--vulkan-validation");
	AddFlag(args, info.shader_validation_enabled, "--shader-validation");
	args << "--shader-log-direction" << EnumToText(info.shader_log_direction);
	args << "--shader-log-folder" << info.shader_log_folder;
	AddFlag(args, info.command_buffer_dump_enabled, "--command-buffer-dump");
	args << "--command-buffer-dump-folder" << info.command_buffer_dump_folder;
	args << "--printf-direction" << EnumToText(info.printf_direction);
	args << "--printf-output-file" << info.printf_output_file;
	AddFlag(args, info.profiler_enabled, "--profile");
	AddFlag(args, info.pro_enabled, "--trinity");
	if (info.pro_enabled) {
		args << "--pssr-upscaler" << EnumToText(info.pssr_upscaler);
		if (info.pssr_upscaler == Configuration::PssrUpscaler::DLSS) {
			args << "--dlss-folder" << info.dlss_folder;
		} else if (info.pssr_upscaler == Configuration::PssrUpscaler::FSR) {
			args << "--fsr-folder" << info.fsr_folder;
		}
	}
	AddFlag(args, info.amd_cpu_enabled, "--amd-cpu");
	AddFlag(args, info.guest_tsc_enabled, "--guest-tsc");
#if defined(_WIN32)
	AddFlag(args, info.red_zone_protection_enabled, "--redzone");
#endif
	for (const auto& binding: info.host_input_mapping) {
		args << "--keymap" << binding;
	}
	AddFlag(args, info.renderdoc_enabled, "--rd");

	QString game = info.basedir;
	if (!info.elf.isEmpty() && !GameContent::IsArchive(info.basedir)) {
		game = QDir(info.basedir).filePath(info.elf);
	}
	args << "--game" << game;
	if (!info.addons_dir.isEmpty()) {
		args << "--addcont-dir" << info.addons_dir;
	}
	for (const auto& entry: info.addcont) {
		args << "--addcont" << entry;
	}

	const auto patch_plan = Cheats::PlanPath(info.title_id);
	if (QFileInfo::exists(patch_plan)) {
		args << "--game-patch" << patch_plan;
	}

	return args;
}

#ifdef __linux__
static QString BashQuote(QString value) {
	value.replace('\'', "'\\''");
	return QStringLiteral("'") + value + QStringLiteral("'");
}

static bool CreateBashScript(const QString& interpreter, const QStringList& args,
                             const QString& file_name) {
	QFile file(file_name);
	if (file.open(QIODevice::WriteOnly | QIODevice::Text)) {
		QTextStream s(&file);

		s << "#!/bin/bash\n";
		s << BashQuote(interpreter);
		for (const auto& arg: args) {
			s << " " << BashQuote(arg);
		}
		s << "\n";
		s << "echo Press any key...\n";
		s << "read -n1\n";

		file.close();

		return file.setPermissions(file.permissions() | QFile::ExeUser | QFile::ExeOwner |
		                           QFile::ExeGroup);
	}
	return false;
}

// Find a terminal and its command separator.
static bool FindTerminal(QString* program, QStringList* prefix) {
	struct TerminalSpec {
		const char* executable;
		const char* separator; // nullptr when the command follows immediately
	};

	static const TerminalSpec candidates[] = {
	    {"x-terminal-emulator", "-e"},
	    {"gnome-terminal", "--"},
	    {"konsole", "-e"},
	    {"xfce4-terminal", "-x"},
	    {"mate-terminal", "--"},
	    {"tilix", "-e"},
	    {"alacritty", "-e"},
	    {"kitty", nullptr},
	    {"foot", nullptr},
	    {"wezterm", "-e"},
	    {"urxvt", "-e"},
	    {"xterm", "-e"},
	};

	const auto try_candidate = [program, prefix](const QString& executable, const char* separator) {
		const auto resolved = QStandardPaths::findExecutable(executable);
		if (resolved.isEmpty()) {
			return false;
		}
		*program = resolved;
		prefix->clear();
		if (separator != nullptr) {
			*prefix << QString::fromLatin1(separator);
		}
		return true;
	};

	if (const auto from_env = qEnvironmentVariable("TERMINAL"); !from_env.isEmpty()) {
		// Reuse the known separator for an explicit terminal.
		const auto  env_name  = QFileInfo(from_env).fileName();
		const char* separator = "-e";
		for (const auto& candidate: candidates) {
			if (env_name == QLatin1String(candidate.executable)) {
				separator = candidate.separator;
				break;
			}
		}
		if (try_candidate(from_env, separator)) {
			return true;
		}
	}

	for (const auto& candidate: candidates) {
		if (try_candidate(QString::fromLatin1(candidate.executable), candidate.separator)) {
			return true;
		}
	}

	return false;
}
#endif

void MainDialog::RunInterpreter(QProcess* process, const Configuration& info) {
	const auto& interpreter = m_p->GetInterpreter();

	QFileInfo f(interpreter);
	auto      dir = f.absoluteDir();

	auto args = CreateEmulatorArgs(info);
	if (args.isEmpty()) {
		QMessageBox::critical(this, tr("Error"), tr("Invalid emulator configuration"));
		QApplication::quit();
		return;
	}

#ifdef __linux__
	auto bash_file_name = dir.filePath(KYTY_BASH_FILE);
	if (!CreateBashScript(interpreter, args, bash_file_name)) {
		QMessageBox::critical(this, tr("Error"), tr("Can't create file:\n") + bash_file_name);
		QApplication::quit();
		return;
	}

	{
		QString     terminal;
		QStringList terminal_prefix;
		// Pass the script as a file argument (not bash -c) so paths with spaces work.
		if (FindTerminal(&terminal, &terminal_prefix)) {
			process->setProgram(terminal);
			process->setArguments(terminal_prefix + QStringList {"bash", bash_file_name});
		} else {
			// Run without a terminal as a fallback.
			process->setProgram(QStringLiteral("bash"));
			process->setArguments({bash_file_name});
		}
	}
#elif defined(_WIN32)
	{
		// Launch the emulator directly with no console window. Output goes
		// to the per-game log file, and the process handle belongs to the
		// emulator itself so relaunching can stop a previous run precisely.
		process->setProgram(interpreter);
		process->setArguments(args);
		process->setProcessChannelMode(QProcess::MergedChannels);
		process->setStandardOutputFile(m_p->CreateLogFile(info));
	}
#else
	process->setProgram(interpreter);
	process->setArguments(args);
#endif
	process->setWorkingDirectory(dir.path());
#if defined(_WIN32)
	process->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
		args->flags |= static_cast<uint32_t>(CREATE_NO_WINDOW);
	});
#endif
	process->start();
	// Report immediate launch failures on all platforms.
	if (!process->waitForStarted(5000)) {
		QMessageBox::critical(
		    this, tr("Error"),
		    tr("Failed to start:\n%1\n\n%2").arg(process->program(), process->errorString()));
		return;
	}
	process->waitForFinished(100);
}

void MainDialog::WriteSettings(QSettings& s) {
	MainDialogPrivate::WriteSettings(s);
}

void MainDialog::ReadSettings(QSettings& s) {
	MainDialogPrivate::ReadSettings(s);
}

void MainDialog::resizeEvent(QResizeEvent* event) {
	emit Resize();
	QMainWindow::resizeEvent(event);
}

void MainDialog::changeEvent(QEvent* event) {
	if (event->type() == QEvent::PaletteChange) {
		m_p->UpdateToolbarIcons();
	}
	QMainWindow::changeEvent(event);
}

void MainDialog::closeEvent(QCloseEvent* event) {
	m_p->SavePlaytime();
	m_p->SaveWindowState();
	QMainWindow::closeEvent(event);
}

void MainDialogPrivate::WriteSettings(QSettings& s) {
	s.beginGroup(SETTINGS_MAIN_DIALOG);

	if (!g_last_geometry.isEmpty()) {
		s.setValue(SETTINGS_MAIN_LAST_GEOMETRY, g_last_geometry);
	}
	if (!g_last_state.isEmpty()) {
		s.setValue(SETTINGS_MAIN_LAST_STATE, g_last_state);
	}
	s.setValue(SETTINGS_CHECK_UPDATES, g_check_updates_on_startup);
	s.setValue(SETTINGS_THEME, g_theme);
	if (!g_pkg_install_path.isEmpty()) {
		s.setValue(SETTINGS_PKG_INSTALL_PATH, g_pkg_install_path);
	}

	s.endGroup();
}

void MainDialogPrivate::ReadSettings(QSettings& s) {
	s.beginGroup(SETTINGS_MAIN_DIALOG);

	g_last_geometry = s.value(SETTINGS_MAIN_LAST_GEOMETRY, g_last_geometry).toByteArray();
	g_last_state    = s.value(SETTINGS_MAIN_LAST_STATE, g_last_state).toByteArray();
	g_check_updates_on_startup = s.value(SETTINGS_CHECK_UPDATES, false).toBool();
	g_theme = s.value(SETTINGS_THEME, 0).toInt();
	if (g_theme < 0 || g_theme > 2) {
		g_theme = 0;
	}
	g_pkg_install_path = s.value(SETTINGS_PKG_INSTALL_PATH).toString();
	LauncherTheme::ApplyTheme(static_cast<LauncherTheme::Theme>(g_theme));

	s.endGroup();
}

void MainDialogPrivate::Run(const QString& activity) {
	if (!m_ui->widget->GetSelectedItem() || m_ui->widget->GetSelectedItem()->Offline()) return;
	if (m_update_checker->IsInstalling()) {
		return;
	}

	if (m_process.state() != QProcess::NotRunning || !m_runtime_lock.tryLock()) {
		QMessageBox::warning(m_main_dialog, tr("Smart Launch"),
		                     tr("A game or save operation is already active. Finish it before starting another game."));
		return;
	}
	m_running_item = m_ui->widget->GetSelectedItem();
	auto info = m_ui->widget->CreateConfiguration(*m_running_item);
	info->launch_activity = activity;
	// The fullscreen library is a session choice. Never rewrite the saved game profile.
	info->fullscreen_enabled |= m_main_dialog->isFullScreen() || m_fullscreen->isChecked();
	QProgressDialog progress(tr("Checking game files, Vulkan and save backups…"), {}, 0, 0, m_main_dialog);
	progress.setWindowTitle(tr("Smart Launch"));
	progress.setWindowModality(Qt::ApplicationModal);
	progress.setCancelButton(nullptr);
	progress.setMinimumDuration(0);
	QFutureWatcher<QJsonObject> task;
	QEventLoop loop;
	connect(&task, &QFutureWatcher<QJsonObject>::finished, &loop, &QEventLoop::quit);
	task.setFuture(QtConcurrent::run([base = info->basedir, elf = info->elf, gpu = info->gpu_index]() {
		auto report = Launch::Check(base, gpu, elf);
		if (report["ok"].toBool()) {
			const auto error = Launch::Backup(Launch::Runtime(), report["saveTitle"].toString());
			if (!error.isEmpty()) report["errors"] = QJsonArray{error};
		}
		return report;
	}));
	progress.show();
	loop.exec();
	progress.close();
	const auto report = task.result();
	auto errors = report["errors"].toArray().toVariantList();
	QStringList messages;
	for (const auto& e : errors) messages << e.toString();
	if (!messages.isEmpty()) {
		for (const QJsonValue gpu : report["devices"].toArray()) {
			if (!gpu["compatible"].toBool())
				messages << gpu["name"].toString() + ": " + gpu["missing"].toVariant().toStringList().join(", ");
		}
		m_runtime_lock.unlock();
		m_running_item = nullptr;
		QMessageBox::warning(m_main_dialog, tr("Smart Launch"), messages.join("\n\n"));
		return;
	}
	if (!m_running_item || m_update_checker->IsInstalling() ||
	    (!report["warnings"].toArray().isEmpty() &&
	     QMessageBox::question(m_main_dialog, tr("Smart Launch"),
	         report["warnings"].toVariant().toStringList().join("\n") + tr("\n\nLaunch anyway?"),
	         QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)) {
		m_runtime_lock.unlock();
		m_running_item = nullptr;
		return;
	}

	m_running_item->SetRunning(true);
	m_controller_preview.SetSuspended(true);
	m_title_sound.SetTitle({});

	m_run_timer.start();
	m_main_dialog->RunInterpreter(&m_process, *info);

	if (m_process.state() == QProcess::NotRunning && m_running_item != nullptr) {
		m_runtime_lock.unlock();
		// The emulator never started (see the launch error, if any).
		m_running_item->SetRunning(false);
		m_running_item = nullptr;
	}

	Update();
}

void MainDialogPrivate::InstallPackage() {
	if (m_process.state() != QProcess::NotRunning) {
		QMessageBox::warning(m_main_dialog, tr("Install Package"),
		                     tr("The emulator is currently running a game. Wait for it to finish first."));
		return;
	}

	// Select the .pkg file to install.
	const auto pkg_path = QFileDialog::getOpenFileName(
	    m_main_dialog, tr("Select PS4/PS5 Package (.pkg)"),
	    QDir::homePath(), tr("Package Files (*.pkg);;All Files (*)"));
	if (pkg_path.isEmpty()) {
		return;
	}

	// Determine the extraction destination.
	QString extract_dir = g_pkg_install_path;
	if (extract_dir.isEmpty()) {
		extract_dir = QFileDialog::getExistingDirectory(
		    m_main_dialog, tr("Select folder to extract package into"),
		    QDir::homePath());
		if (extract_dir.isEmpty()) {
			return;
		}
		// Remember the chosen path for next time.
		g_pkg_install_path = extract_dir;
		m_ui->widget->WriteSettings();
	}

	QDir extract_qdir(extract_dir);
	if (!extract_qdir.exists() && !extract_qdir.mkpath(QStringLiteral("."))) {
		QMessageBox::critical(m_main_dialog, tr("Install Package"),
		                      tr("Cannot create extraction folder:\n%1").arg(extract_dir));
		return;
	}

	const auto interpreter = GetInterpreter();
	if (interpreter.isEmpty()) {
		QMessageBox::critical(m_main_dialog, tr("Error"), tr("Invalid emulator configuration"));
		return;
	}

	// Keep incomplete installs separate from the library and previous installs.
	QTemporaryDir staging(extract_qdir.filePath(QStringLiteral(".kyty-install-XXXXXX")));
	if (!staging.isValid()) {
		QMessageBox::critical(m_main_dialog, tr("Install Package"), staging.errorString());
		return;
	}
	QProcess install_process;
	install_process.setProgram(interpreter);
	install_process.setArguments(QStringList { QStringLiteral("--install-pkg"), pkg_path,
	                                           QStringLiteral("--install-pkg-dir"), staging.path() });
	install_process.setWorkingDirectory(QFileInfo(interpreter).absoluteDir().path());
	install_process.setProcessChannelMode(QProcess::MergedChannels);
#if defined(_WIN32)
	install_process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
		args->flags |= static_cast<uint32_t>(CREATE_NO_WINDOW);
	});
#endif

	// Extraction of large packages takes minutes, so run asynchronously behind a
	// progress dialog that shows the parser's progress and the destination folder.
	QString install_output;
	QString pending_line;
	qint64  bytes_done  = 0;
	qint64  bytes_total = 0;
	int     files_done  = 0;
	int     files_total = 0;
	QString stage       = QStringLiteral("scanning");
	qint64  scan_bytes  = 0;
	const auto format_bytes = [](qint64 bytes) {
		if (bytes >= (qint64 {1} << 30)) {
			return QStringLiteral("%1 GB").arg(bytes / double(qint64 {1} << 30), 0, 'f', 2);
		}
		if (bytes >= (qint64 {1} << 20)) {
			return QStringLiteral("%1 MB").arg(bytes / double(qint64 {1} << 20), 0, 'f', 1);
		}
		return QStringLiteral("%1 KB").arg(bytes / 1024.0, 0, 'f', 0);
	};

	QProgressDialog progress(
	    tr("Extracting package into:\n%1\n\nThis can take a while for large packages.")
	        .arg(QDir::toNativeSeparators(extract_dir)),
	    tr("Cancel"), 0, 0, m_main_dialog);
	progress.setWindowTitle(tr("Install Package"));
	progress.setWindowModality(Qt::WindowModal);
	progress.setMinimumDuration(0);
	progress.setAutoClose(false);
	progress.setAutoReset(false);

	const auto update_label = [&]() {
		QString text;
		if (stage == QLatin1String("scanning")) {
			text = tr("Scanning package...");
			if (scan_bytes > 0) {
				text += tr("\n\n%1 read so far.").arg(format_bytes(scan_bytes));
			} else {
				text += tr("\n\nReading the package to find its filesystem...");
			}
		} else {
			text = tr("Extracting package into:\n%1").arg(QDir::toNativeSeparators(extract_dir));
			if (bytes_total > 0) {
				const qint64 permille = bytes_done * 1000 / bytes_total;
				text += tr("\n\n%1%  (%2 of %3)")
				            .arg(permille / 10.0, 0, 'f', 1)
				            .arg(format_bytes(bytes_done), format_bytes(bytes_total));
			}
			if (files_total > 0) {
				text += tr("  -  %1/%2 files").arg(files_done).arg(files_total);
			}
		}
		progress.setLabelText(text);
	};

	connect(&install_process, &QProcess::readyReadStandardOutput, &progress, [&]() {
		const auto chunk = install_process.readAllStandardOutput();
		const auto text  = QString::fromLocal8Bit(chunk.constData(), chunk.size());
		install_output += text;
		pending_line += text;
		auto lines = pending_line.split(QLatin1Char('\n'));
		pending_line = lines.takeLast(); // keep the incomplete tail
		for (const auto& line: lines) {
			if (line.startsWith(QStringLiteral("KYTY_STAGE="))) {
				stage = line.mid(11).trimmed();
			} else if (line.startsWith(QStringLiteral("KYTY_SCAN_BYTES="))) {
				scan_bytes = line.mid(16).toLongLong();
			} else if (line.startsWith(QStringLiteral("KYTY_PROGRESS="))) {
				const auto parts = line.mid(14).split(QLatin1Char('/'));
				if (parts.size() == 2) {
					bytes_done  = parts.at(0).toLongLong();
					bytes_total = parts.at(1).toLongLong();
				}
			} else if (line.startsWith(QStringLiteral("KYTY_FILES="))) {
				const auto parts = line.mid(11).split(QLatin1Char('/'));
				if (parts.size() == 2) {
					files_done  = parts.at(0).toInt();
					files_total = parts.at(1).toInt();
				}
			}
		}
		if (bytes_total > 0) {
			progress.setMaximum(1000);
			progress.setValue(static_cast<int>(bytes_done * 1000 / bytes_total));
		}
		update_label();
	});
	connect(&install_process,
	        qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
	        &progress, &QProgressDialog::accept);
	connect(&install_process, &QProcess::errorOccurred, &progress,
	        [&progress](QProcess::ProcessError error) {
		        if (error == QProcess::FailedToStart) {
			        progress.close();
		        }
	        });
	connect(&progress, &QProgressDialog::canceled, &install_process, &QProcess::kill);

	install_process.start();
	progress.exec();

	if (install_process.error() == QProcess::FailedToStart) {
		QMessageBox::critical(
		    m_main_dialog, tr("Install Package"),
		    tr("Failed to start emulator:\n%1\n\nArguments: %2\nWorking folder: %3\n\n%4")
		        .arg(install_process.program(),
		             install_process.arguments().join(QLatin1Char(' ')),
		             QDir::toNativeSeparators(install_process.workingDirectory()),
		             install_process.errorString()));
		return;
	}
	if (install_process.state() != QProcess::NotRunning) {
		install_process.kill();
		install_process.waitForFinished(5000);
		install_output += QString::fromLocal8Bit(
		    install_process.readAllStandardOutput().constData());
		QMessageBox::warning(m_main_dialog, tr("Install Package"),
		                     tr("Package installation was cancelled or did not finish."));
		return;
	}
	install_output += QString::fromLocal8Bit(install_process.readAllStandardOutput().constData());

	QString content_id;
	int     extracted = 0;
	for (const auto& line: install_output.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
		if (line.startsWith(QStringLiteral("PKG_CONTENT_ID="))) {
			content_id = line.mid(QStringLiteral("PKG_CONTENT_ID=").length()).trimmed();
		} else if (line.startsWith(QStringLiteral("PKG_EXTRACTED="))) {
			extracted = line.mid(QStringLiteral("PKG_EXTRACTED=").length()).trimmed().toInt();
		}
	}

	if (install_process.exitStatus() != QProcess::NormalExit || install_process.exitCode() != 0 ||
	    extracted <= 0 || (files_total > 0 && extracted < files_total)) {
		QString reason;
		if (install_process.exitCode() == 2) {
			reason = tr("This package is encrypted and cannot be installed. "
			            "Decrypt it externally first, then import the plaintext .pkg or extracted game folder.");
		} else {
			reason = tr("Extraction failed (exit code %1).").arg(install_process.exitCode());
		}
		// Include the tail of the emulator output so the failure is diagnosable.
		auto tail_lines = install_output.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
		while (tail_lines.size() > 12) {
			tail_lines.removeFirst();
		}
		if (!tail_lines.isEmpty()) {
			reason += QStringLiteral("\n\n") + tail_lines.join(QLatin1Char('\n'));
		}
		QMessageBox::critical(m_main_dialog, tr("Install Package"), reason);
		return;
	}

	// The emulator extracts into <install-pkg-dir>/pfs_files. Give each install its
	// own per-game folder so a later install never deletes an earlier game.
	const auto pkg_out = QFileInfo(QDir(staging.path()), QStringLiteral("pfs_files"));
	if (!pkg_out.exists() || !pkg_out.isDir()) {
		QMessageBox::critical(m_main_dialog, tr("Install Package"),
		                      tr("Extraction did not produce a usable game folder."));
		return;
	}

	QString folder_name = content_id;
	if (folder_name.isEmpty()) {
		folder_name = QFileInfo(pkg_path).baseName();
	}
	for (auto& ch: folder_name) {
		if (!ch.isLetterOrNumber() && ch != QLatin1Char('-') && ch != QLatin1Char('_') &&
		    ch != QLatin1Char('.')) {
			ch = QLatin1Char('_');
		}
	}
	if (folder_name.isEmpty() || folder_name == "." || folder_name == "..") {
		QMessageBox::critical(m_main_dialog, tr("Install Package"), tr("Invalid package name."));
		return;
	}
	QString game_folder = extract_qdir.filePath(folder_name);
	for (int copy = 2; QFileInfo::exists(game_folder); ++copy) {
		game_folder = extract_qdir.filePath(tr("%1 (%2)").arg(folder_name).arg(copy));
	}
	if (!QDir().rename(pkg_out.absoluteFilePath(), game_folder)) {
		staging.setAutoRemove(false);
		QMessageBox::critical(m_main_dialog, tr("Install Package"),
		                      tr("Could not move the game. Extracted files remain at:\n%1")
		                          .arg(QDir::toNativeSeparators(pkg_out.absoluteFilePath())));
		return;
	}

	// Add the game folder as a game directory if not already present.
	const auto normalized = QDir::cleanPath(QDir::fromNativeSeparators(game_folder));
	bool already = false;
	for (const auto& dir: m_ui->widget->GetGameDirectories()) {
		if (QDir::cleanPath(QDir::fromNativeSeparators(dir)) == normalized) {
			already = true;
			break;
		}
	}
	if (!already) {
		m_ui->widget->AddGameDirectory(game_folder);
	}

	// The library only lists folders that contain a launchable eboot.bin. Check
	// before telling the user the game was added.
	bool has_eboot = false;
	{
		QDirIterator it(game_folder, {QStringLiteral("eboot.bin")}, QDir::Files,
		                QDirIterator::Subdirectories);
		has_eboot = it.hasNext();
	}
	if (!has_eboot) {
		QMessageBox::warning(
		    m_main_dialog, tr("Package Installed"),
		    tr("Package \"%1\" was extracted (%2 file(s)) to:\n%3\n\n"
		       "No eboot.bin was found, so the game cannot be launched from the list.")
		        .arg(content_id.isEmpty() ? QFileInfo(pkg_path).baseName() : content_id)
		        .arg(extracted)
		        .arg(QDir::toNativeSeparators(game_folder)));
		m_ui->widget->ScanGameDirectory();
		return;
	}

	m_ui->widget->SearchField()->clear();
	m_ui->widget->ScanGameDirectory();
	QMessageBox::information(
	    m_main_dialog, tr("Package Installed"),
	    tr("Installed \"%1\" (%2 file(s)) to:\n%3\n\nThe game has been added to your library.")
	        .arg(content_id.isEmpty() ? QFileInfo(pkg_path).baseName() : content_id)
	        .arg(extracted)
	        .arg(QDir::toNativeSeparators(game_folder)));

}

QString MainDialogPrivate::CreateLogFile(const Configuration& info) {
	QDir log_dir(
	    QFileInfo(m_interpreter).absoluteDir().filePath(QStringLiteral("_Logs")));
	log_dir.mkpath(QStringLiteral("."));

	QString sanitized;
	for (const auto ch: info.title_id.trimmed()) {
		sanitized += (ch.isLetterOrNumber() || ch == QLatin1Char('-') || ch == QLatin1Char('_'))
		                 ? ch
		                 : QLatin1Char('_');
	}
	if (sanitized.isEmpty()) {
		sanitized = QStringLiteral("last");
	}
	m_last_log_path = log_dir.filePath(sanitized + QStringLiteral(".log"));
	QFile::remove(m_last_log_path);
	return m_last_log_path;
}

void MainDialogPrivate::OpenLogFolder() {
	QDir log_dir(
	    QFileInfo(m_interpreter).absoluteDir().filePath(QStringLiteral("_Logs")));
	if (!log_dir.exists()) {
		log_dir.mkpath(QStringLiteral("."));
	}
	QDesktopServices::openUrl(QUrl::fromLocalFile(log_dir.absolutePath()));
}

void MainDialogPrivate::ShowFailureDialog(int exitCode, QProcess::ExitStatus exitStatus) {
	const QString reason =
	    (exitStatus == QProcess::CrashExit)
	        ? tr("The emulator crashed.")
	        : tr("The emulator exited with code %1.").arg(exitCode);
	QString detail = tr("\n\nFull output was saved to:\n%1").arg(m_last_log_path);
	QFile log(m_last_log_path);
	if (log.open(QIODevice::ReadOnly)) {
		log.seek(qMax<qint64>(0, log.size() - 65536));
		const auto advice = Launch::Diagnosis(QString::fromUtf8(log.readAll()));
		if (!advice.isEmpty()) detail.prepend("\n\n" + advice);
	}
	if (m_run_timer.isValid()) {
		const qint64 ms    = m_run_timer.elapsed();
		const qint64 total = ms / 1000;
		const QString elapsed =
		    tr("%1:%2:%3")
		        .arg(total / 3600)
		        .arg((total / 60) % 60, 2, 10, QLatin1Char('0'))
		        .arg(total % 60, 2, 10, QLatin1Char('0'));
		const int64_t log_bytes = QFileInfo(m_last_log_path).size();
		QString       log_size;
		if (log_bytes < 0) {
			log_size = tr("unknown size");
		} else if (log_bytes < 1024) {
			log_size = tr("%1 B").arg(log_bytes);
		} else if (log_bytes < 1024 * 1024) {
			log_size = tr("%1 KiB").arg(log_bytes / 1024);
		} else {
			log_size = tr("%1 MiB").arg(log_bytes / (1024 * 1024));
		}
		detail += tr("\n\nRan %1 � log %2").arg(elapsed, log_size);
	}
	QMessageBox box(QMessageBox::Warning, tr("Game failed"), reason + detail, QMessageBox::Ok,
	                m_main_dialog);
	box.addButton(tr("Open Log Folder"), QMessageBox::ActionRole);
	box.exec();
	auto* clicked = box.clickedButton();
	if (clicked != nullptr && box.buttonRole(clicked) == QMessageBox::ActionRole) {
		OpenLogFolder();
	}
}

void MainDialogPrivate::Update() {
	const auto* item = m_ui->widget->GetSelectedItem();


	bool run_enabled = (m_process.state() == QProcess::NotRunning && item != nullptr &&
	                    !m_update_checker->IsInstalling());
	bool    folder_open = false;
	bool    has_patches = false;
	QString status_text;


	const int games = m_ui->widget->GetGameCount();
	status_text     = games == 1 ? tr("1 game") : tr("%1 games").arg(games);

	if (item != nullptr) {
		const auto& info = item->GetInfo();
		auto        dir  = info.basedir;
		run_enabled = run_enabled && !dir.isEmpty() && !item->Offline();
		folder_open = !dir.isEmpty() && !Common::IsSupportedArchive(GameContent::ToPath(dir));
		if (!info.name.isEmpty()) {
			const QString name   = info.name.toHtmlEscaped();
			const QString serial = info.title_id.toHtmlEscaped();
			if (item->IsRunning()) {
				const QString accent =
				    m_main_dialog->palette().color(QPalette::Highlight).name();
				status_text +=
				    tr(" | <span style='color:%1'>RUNNING</span> <b>%2</b> (%3)")
				        .arg(accent, name, serial);
			} else if (serial.isEmpty()) {
				status_text += tr(" | <b>%1</b>").arg(name);
			} else {
				status_text += tr(" | <b>%1</b> (%2)").arg(name, serial);
			}
		}
		if (item->Offline()) status_text += tr(" | Offline");
		has_patches  = Cheats::IsSupportedTitleId(info.title_id);
	}

	const bool item_busy = (item != nullptr && item->IsRunning());

	m_ui->widget->SetRunEnabled(run_enabled);
	m_action_run->setEnabled(run_enabled);
	m_action_details->setEnabled(item != nullptr);
	m_action_edit->setEnabled(item != nullptr && !item_busy);
	m_action_delete->setEnabled(item != nullptr && !item_busy &&
	                            item->GetInfo().custom_settings);
	m_action_open_folder->setEnabled(folder_open && !item->Offline());
	m_action_patches->setEnabled(item != nullptr && !item_busy && has_patches);
	m_action_trophies->setEnabled(item != nullptr && !item->Offline());

	m_status_games->setText(status_text);

	if (m_process.state() != QProcess::NotRunning) {
		m_controller_preview.SetSuspended(true);
		return;
	}
	m_controller_preview.SetSuspended(false);
	m_controller_preview.SetColor(m_ui->widget->GetGlobalControllerColor());
}

#include "mainDialog.moc"
