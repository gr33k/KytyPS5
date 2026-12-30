#ifndef CONFIGURATION_LIST_WIDGET_H
#define CONFIGURATION_LIST_WIDGET_H

#include "configuration.h"
#include "libraryDatabase.h"

#include <QMap>
#include <QString>
#include <QStringList>
#include <QWidget>

#include <memory>
#include <vector>
#include <QFutureWatcher>

struct LibraryEntry;
class ConfigurationItem;
class CompatibilityDatabase;
class ControllerPreview;
class CoverFlow;
class QLineEdit;
class QTreeWidgetItem;

namespace Ui {
class ConfigurationListWidget;
} // namespace Ui

class ConfigurationListWidget: public QWidget {
	Q_OBJECT

public:
	explicit ConfigurationListWidget(QWidget* parent = nullptr);
	~ConfigurationListWidget() override;

	void SetRunEnabled(bool flag);
	void SetRuntimeDirectory(const QString& directory) { m_runtime_directory = directory; }
	void SetControllerPreview(ControllerPreview* preview);

	[[nodiscard]] const ConfigurationItem* GetSelectedItem() const { return m_selected_item; }
	ConfigurationItem*                     GetSelectedItem() { return m_selected_item; }

	[[nodiscard]] const QString& GetSettingsFile() const { return m_settings_file; }
	[[nodiscard]] const QString& GetGlobalControllerColor() const {
		return m_global_info.controller.color;
	}
	[[nodiscard]] std::unique_ptr<Configuration>
	CreateConfiguration(const ConfigurationItem& item) const;

	bool EnsureGameDirectory();
	void ScanGameDirectory();
	void ShowDetails();
	void ManageSaves();
	void SmartCheck();
	void RecentlyPlayed();
	bool StartAtLastPlayed() const { return m_start_at_last_played; }
	void SetStartAtLastPlayed(bool enabled);
	LibraryDatabase& Database() { return m_database; }
	QLineEdit* SearchField() const { return m_search; }
	[[nodiscard]] QStringList GetGameDirectories() const { return m_game_dirs; }
	void AddGameDirectory(const QString& directory);
	void ViewTrophies();
	void ViewTrophyOverview();
	int GetColumnCount() const;
	int GetGameCount() const;
	QString GetColumnTitle(int column) const;
	bool IsColumnVisible(int column) const;
	void SetColumnVisible(int column, bool visible);
	enum class View { List, Grid, Flow };
	View CurrentView() const;
	int GridIconWidth() const;
	void SetView(View view);
	void SetFullscreenMargins(bool fullscreen);
	void SetGridSize(int width);

signals:

	void Run(const QString& activity = {});
	void Select();
	void Scanning(bool active);
	void ToggleFullscreen();
	void PreviewControllerColor(const QString& color);

public slots:
	void WriteSettings();
	void ReadSettings();

public slots:

	void edit_configuration();
	void delete_configuartion();
	void edit_global_settings();
	void edit_input_mapping();
	void list_itemDoubleClicked(QTreeWidgetItem* witem, int column);
	void open_game_folder();
	void remove_save_data();
	void compress_game();
	void filter_configurations(const QString& text);
	void EditPatches();

private:
	void FinishScan();
	void ApplyLibrary(const std::vector<LibraryEntry>& entries, bool refresh);
	LibraryDatabase m_database;
	std::vector<LibraryEntry> m_snapshot;
	bool m_initial_scan = true;
	void RefreshFlow();
	ConfigurationItem* FlowStartItem();
	bool m_start_at_last_played = true;
	CoverFlow* m_flow = nullptr;
	QMargins m_windowed_horizontal;
	QMargins m_windowed_vertical;
	quint64 m_flow_generation = 0;
	QFutureWatcher<std::vector<LibraryEntry>>* m_scan = nullptr;
	void               SelectItem(QTreeWidgetItem* witem);
	void               ShowContextMenu(QTreeWidgetItem* witem);
	void               ApplyCompatibility();
	void               ImportGameSettings(QWidget* parent);
	void               ExportGameSettings(QWidget* parent) const;
	[[nodiscard]] bool HasValidGameDirectory() const;

	QLineEdit*                    m_search = nullptr;
	ConfigurationItem*            m_selected_item = nullptr;
	bool                          m_run_enabled   = true;
	Ui::ConfigurationListWidget*  m_ui            = nullptr;
	QString                       m_settings_file;
	QString                       m_runtime_directory;
	QStringList                   m_game_dirs;
	QString                       m_addons_dir;
	QMap<QString, QStringList>    m_addcont; // User add-ons by title ID.
	Configuration                 m_global_info;
	QMap<QString, Configuration*> m_custom_infos;
	CompatibilityDatabase*        m_compatibility = nullptr;
	ControllerPreview*            m_controller_preview = nullptr;
};

#endif // CONFIGURATION_LIST_WIDGET_H
