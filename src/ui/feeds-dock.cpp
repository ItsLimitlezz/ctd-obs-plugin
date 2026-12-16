/*
 * The "CTD Relay · Feeds" dock (SPEC 5.3, H9 to H12, H14): the incoming feeds on a feed server profile (MediaMTX), live,
 * with what each is and how its link is doing, and one click to put them in OBS; below them the issues and the sync
 * groups. It belongs to CTD Relay (there is no separate "CTD Hub"): the CTD Relay dock and CTD OBS's CTD menu open it.
 * Its dock id is still "ctd-hub", so saved window layouts keep restoring it.
 *
 * It reads the profile's shared poller (src/api/poller.h) once a second and never calls the API itself. Every OBS
 * change (sources, scene items) happens here on the UI thread, where the frontend API wants it.
 */

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/platform.h>

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QInputDialog>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPointer>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHideEvent>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QLabel>
#include <QMenu>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QPushButton>
#include <QTableWidget>
#include <QTextDocumentFragment>
#include <QTimer>
#include <QTreeWidget>
#include <QDesktopServices>
#include <QDockWidget>
#include <QUrl>
#include <QHeaderView>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../api/poller.h"
#include "../multistream.h"
#include "../obs/issues.h"
#include "../obs/relay-feed-core.h"
#include "../obs/sync-groups.h"
#include "../sync/sync-plan.h"
#include "../obs/servers.h"
#include "icons.hpp"
#include "ui-workers.hpp"
#include "../obs/ctd-settings.h"

#include <chrono>

namespace {

/* user-visible text, from data/locale */
QString uiText(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

constexpr int kHostRole = Qt::UserRole + 1; /* a profile's host, on its combo item */

constexpr int kHistory = 60; /* bitrate samples kept per stream for its sparkline (2 minutes at 2 s) */

enum Column { ColLive, ColName, ColPublisher, ColTracks, ColBitrate, ColLink, ColIssues, ColInObs, ColCount };

QString qs(const char *value)
{
	return QString::fromUtf8(value ? value : "");
}

/* the "%s" of a printf-style locale string (the RelayFeed.* ones, shared with the C source), filled in order */
QString fillPercentS(QString text, const QStringList &values)
{
	qsizetype from = 0;
	for (const QString &value : values) {
		const qsizetype at = text.indexOf("%s", from);
		if (at < 0)
			break;
		text.replace(at, 2, value);
		from = at + value.size();
	}
	return text;
}

/* F1: the "From CTD Relay" list */
enum RelayColumn { RelayColFeed, RelayColState, RelayColInObs, RelayColAdd, RelayColCount };

constexpr const char *kRelayFeedSource = "ctd_relay_feed_source";
constexpr const char *kRelayFeedScope = "feeds:watch";

/* one feed of a CTD Relay profile, as the list shows it */
struct RelayRow {
	std::string feed;   /* the source's "feed" setting: "landscape", "vertical" or "guest/<slot>" */
	QString label;      /* its name, e.g. "Remote cam 1" */
	QString source;     /* the name a new source gets, before "(CTD Relay)"; also its feed_label */
	bool known = false; /* online is known */
	bool online = false;
	QString problem;
	bool blocking = false;
	QString warning; /* the bitrate warning, or empty */
	QString detail;  /* for the tooltip: codec and size */
};

/* a CTD Relay Feed source in OBS, for one profile and feed */
struct RelayInObs {
	std::string source;
	std::string state; /* its proc's: "live", "offline", "hidden", … */
	QString text;      /* what that means, for people */
};

/* "<profile>\t<feed>" with the feed in its one spelling, or empty if either is unusable */
std::string relayKey(const char *profile, const char *feed)
{
	struct rf_feed parsed;
	if (!profile || !rf_safe_profile_id(profile) || !rf_parse_feed(feed, &parsed))
		return std::string();
	char setting[32];
	rf_feed_setting(&parsed, setting, sizeof(setting));
	return std::string(profile) + "\t" + setting;
}

/* "srtConn" → "SRT" */
QString protocolName(const QString &type)
{
	if (type.startsWith("srt"))
		return "SRT";
	if (type.startsWith("rtmp"))
		return "RTMP";
	if (type.startsWith("rtsp"))
		return "RTSP";
	if (type.startsWith("webRTC"))
		return "WebRTC";
	if (type.startsWith("hls"))
		return "HLS";
	return type;
}

/* the bitrate history as a small line, the latest value written over it */
class Sparkline : public QWidget {
public:
	Sparkline(const std::deque<double> &values, QWidget *parent) : QWidget(parent), values_(values)
	{
		setMinimumSize(110, 22);
	}

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.setRenderHint(QPainter::Antialiasing);
		const double top = values_.empty() ? 0.0 : *std::max_element(values_.begin(), values_.end());
		if (values_.size() > 1 && top > 0) {
			QPainterPath line;
			const double step = (double)width() / (double)(kHistory - 1);
			const double x0 = width() - step * (double)(values_.size() - 1);
			for (size_t i = 0; i < values_.size(); i++) {
				const QPointF point(x0 + step * (double)i,
						    height() - 2 - (values_[i] / top) * (height() - 4));
				if (i == 0)
					line.moveTo(point);
				else
					line.lineTo(point);
			}
			p.setPen(QPen(ctd::cyan(), 1.5));
			p.drawPath(line);
		}
		const double now = values_.empty() ? 0.0 : values_.back();
		p.setPen(ctd::inkBody());
		p.drawText(rect().adjusted(2, 0, -2, 0), Qt::AlignRight | Qt::AlignVCenter,
			   now >= 1000 ? uiText("Common.Mbps").arg(now / 1000.0, 0, 'f', 1)
				       : uiText("Common.Kbps").arg((int)std::lround(now)));
	}

private:
	std::deque<double> values_;
};

/* CTD sources in OBS: what they read, and the scenes they are in */
struct InObs {
	std::string source; /* the first source on this path, for Reconnect and Properties */
	std::set<std::string> scenes;
};

class FeedsDock : public QWidget {
public:
	explicit FeedsDock(QWidget *parent) : QWidget(parent)
	{
		ctd::applyTheme(this);
		/* scrolls instead of squashing, so the dock fits (and docks into) any area */
		auto *layout = new QVBoxLayout(ctd::scrollBody(this));
		layout->setSpacing(10);
		layout->addLayout(ctdHeader(this, "obs-plugin-64.png", uiText("Feeds.Title")));

		/* H9: the profile and its status */
		auto *top = new QHBoxLayout();
		profile_ = new QComboBox(this);
		/* a long profile or scene name shortens in the box rather than widening the dock */
		profile_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
		profile_->setMinimumContentsLength(10);
		auto *manage = new QPushButton(uiText("Feeds.Manage"), this);
		/* S16: the sync clip, for a source's sync check; opens in the browser, to show on a phone or a screen */
		auto *clip = new QPushButton(uiText("Feeds.SyncClip"), this);
		clip->setToolTip(uiText("Feeds.SyncClip.Tooltip"));
		connect(clip, &QPushButton::clicked, this, [] {
			char *file = obs_module_file("sync-clip.html");
			if (file)
				QDesktopServices::openUrl(QUrl::fromLocalFile(QString::fromUtf8(file)));
			bfree(file);
		});
		ctd::button(manage);
		ctd::button(clip);
		top->addWidget(profile_, 1);
		top->addWidget(manage);
		top->addWidget(clip);
		layout->addLayout(top);
		status_ = new QLabel(this);
		status_->setWordWrap(true);
		status_->setProperty("ctdRole", "muted");
		layout->addWidget(status_);

		/* H12 */
		layout->addWidget(ctd::eyebrow(uiText("Feeds.Incoming"), this));
		auto *addAllRow = new QHBoxLayout();
		addAll_ = new QPushButton(uiText("Feeds.AddAllLive"), this);
		grid_ = new QComboBox(this);
		grid_->addItem(uiText("Feeds.Grid.AsTheyAre"), 0);
		grid_->addItem(uiText("Feeds.Grid.2x2"), 2);
		grid_->addItem(uiText("Feeds.Grid.3x3"), 3);
		grid_->addItem(uiText("Feeds.Grid.4x4"), 4);
		ctd::button(addAll_, ctd::Role::Primary);
		addAllRow->addWidget(addAll_);
		addAllRow->addWidget(grid_, 1);
		layout->addLayout(addAllRow);

		/* H13: off unless ticked, per profile */
		auto *autoRow = new QHBoxLayout();
		autoAdd_ = new QCheckBox(uiText("Feeds.AutoAdd"), this);
		autoScene_ = new QComboBox(this);
		autoScene_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
		autoScene_->setMinimumContentsLength(8);
		autoRow->addWidget(autoAdd_);
		autoRow->addWidget(autoScene_, 1);
		layout->addLayout(autoRow);

		/* H8: only when the profile allows changing the server */
		createPath_ = ctd::button(new QPushButton(uiText("Feeds.CreatePath"), this), ctd::Role::Hot);
		layout->addWidget(createPath_);
		action_ = new QLabel(this);
		action_->setWordWrap(true);
		layout->addWidget(action_);

		/* H10 */
		table_ = new QTableWidget(0, ColCount, this);
		table_->setHorizontalHeaderLabels({"", uiText("Feeds.Column.Stream"), uiText("Feeds.Column.Publisher"),
						   uiText("Feeds.Column.Tracks"), uiText("Feeds.Column.Bitrate"),
						   uiText("Feeds.Column.Link"), uiText("Feeds.Column.Issues"),
						   uiText("Feeds.Column.InObs")});
		table_->verticalHeader()->setVisible(false);
		table_->setSelectionBehavior(QAbstractItemView::SelectRows);
		table_->setSelectionMode(QAbstractItemView::SingleSelection);
		table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
		table_->setContextMenuPolicy(Qt::CustomContextMenu);
		table_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
		table_->horizontalHeader()->setSectionResizeMode(ColInObs, QHeaderView::Stretch);
		table_->horizontalHeader()->setFont(ctd::font(ctd::Face::Mono, 10, QFont::Bold, true, 1.0));
		table_->setShowGrid(false);
		table_->setMinimumHeight(110);
		layout->addWidget(table_, 1);

		/* F1: a CTD Relay profile's feeds, each one click from a CTD Relay Feed source */
		layout->addWidget(ctd::eyebrow(uiText("Feeds.Relay.Title"), this));
		relayNote_ = new QLabel(this);
		relayNote_->setWordWrap(true);
		relayNote_->setOpenExternalLinks(true);
		relayNote_->setTextInteractionFlags(Qt::TextBrowserInteraction);
		layout->addWidget(relayNote_);
		auto *relayTop = new QHBoxLayout();
		relayProfile_ = new QComboBox(this);
		relayProfile_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
		relayProfile_->setMinimumContentsLength(10);
		relayAllow_ = ctd::button(new QPushButton(uiText("RelayFeed.Allow.Button"), this));
		relayTop->addWidget(relayProfile_, 1);
		relayTop->addWidget(relayAllow_);
		layout->addLayout(relayTop);
		relayFeeds_ = new QTreeWidget(this);
		relayFeeds_->setColumnCount(RelayColCount);
		relayFeeds_->setHeaderLabels({uiText("Feeds.Relay.Column.Feed"), uiText("Feeds.Relay.Column.State"),
					      uiText("Feeds.Column.InObs"), ""});
		relayFeeds_->setRootIsDecorated(false);
		relayFeeds_->setIndentation(14);
		relayFeeds_->setSelectionMode(QAbstractItemView::NoSelection);
		relayFeeds_->setMinimumHeight(70);
		relayFeeds_->setMaximumHeight(190);
		relayFeeds_->header()->setStretchLastSection(false);
		relayFeeds_->header()->setSectionResizeMode(QHeaderView::ResizeToContents);
		relayFeeds_->header()->setSectionResizeMode(RelayColState, QHeaderView::Stretch);
		relayFeeds_->header()->setFont(ctd::font(ctd::Face::Mono, 10, QFont::Bold, true, 1.0));
		layout->addWidget(relayFeeds_);
		relayAction_ = new QLabel(this);
		relayAction_->setWordWrap(true);
		relayAction_->setProperty("ctdRole", "muted");
		layout->addWidget(relayAction_);
		connect(relayAllow_, &QPushButton::clicked, this, [this] {
			/* doesn't wait: the request's state shows from the next snapshot on */
			ms_request_scopes(kRelayFeedScope, obs_module_text("RelayFeed.Allow.Reason"));
			relaySeq_ = kRelayRebuild;
			refreshRelay();
		});
		connect(relayProfile_, QOverload<int>::of(&QComboBox::activated), this, [this](int) {
			relayPicked_ = relayProfile_->currentData().toString().toStdString();
			relaySeq_ = kRelayRebuild;
			relayAction_->clear();
			refreshRelay();
		});
		auto *relayTimer = new QTimer(this);
		connect(relayTimer, &QTimer::timeout, this, [this] { refreshRelay(); });
		relayTimer->start(1000);

		/* D2: the issues panel; hover one for its likely cause */
		layout->addWidget(ctd::eyebrow(uiText("Feeds.Issues"), this));
		issues_ = new QListWidget(this);
		issues_->setMinimumHeight(48);
		issues_->setMaximumHeight(110);
		issues_->setWordWrap(true);
		issues_->setContextMenuPolicy(Qt::CustomContextMenu);
		layout->addWidget(issues_);
		connect(issues_, &QListWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
			QListWidgetItem *item = issues_->itemAt(pos);
			if (!item)
				return;
			QMenu menu(this);
			for (const QString &action : item->data(Qt::UserRole + 1).toStringList()) {
				const QString id = action.section('\t', 0, 0), label = action.section('\t', 1);
				const QString issue = item->data(Qt::UserRole).toString();
				menu.addAction(label, [this, issue, id] { applyFix(issue, id); });
			}
			if (!menu.isEmpty())
				menu.exec(issues_->viewport()->mapToGlobal(pos));
		});
		connect(issues_, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem *item) {
			const QStringList actions = item->data(Qt::UserRole + 1).toStringList();
			if (!actions.isEmpty())
				applyFix(item->data(Qt::UserRole).toString(), actions.first().section('\t', 0, 0));
		});

		/* S15: the sync groups, each with its members' lock state, timecode, offset and delay; hidden while none */
		syncLabel_ = ctd::eyebrow(uiText("Feeds.SyncGroups"), this);
		layout->addWidget(syncLabel_);
		sync_ = new QTreeWidget(this);
		sync_->setColumnCount(5);
		sync_->setHeaderLabels({uiText("Feeds.Sync.Column.Group"), uiText("Feeds.Sync.Column.State"),
					uiText("Feeds.Sync.Column.Timecode"), uiText("Feeds.Sync.Column.Offset"),
					uiText("Feeds.Sync.Column.Delay")});
		sync_->setRootIsDecorated(true);
		sync_->setMinimumHeight(70);
		sync_->setMaximumHeight(140);
		sync_->header()->setStretchLastSection(false);
		sync_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
		sync_->header()->setFont(ctd::font(ctd::Face::Mono, 10, QFont::Bold, true, 1.0));
		layout->addWidget(sync_);
		syncLabel_->hide();
		sync_->hide();

		/* F6 (docs/timecode-sync.md): the selected group's Auto-sync and Sync all, local members, nudges */
		syncControls_ = new QWidget(this);
		auto *controls = new QHBoxLayout(syncControls_);
		controls->setContentsMargins(0, 0, 0, 0);
		autoSync_ = new QCheckBox(uiText("Feeds.Sync.AutoSync"), syncControls_);
		autoSync_->setToolTip(uiText("Feeds.Sync.AutoSync.Tooltip"));
		syncAll_ = new QPushButton(uiText("Feeds.Sync.SyncAll"), syncControls_);
		syncAll_->setToolTip(uiText("Feeds.Sync.SyncAll.Tooltip"));
		addLocal_ = new QPushButton(uiText("Feeds.Sync.AddSource"), syncControls_);
		addLocal_->setToolTip(uiText("Feeds.Sync.AddSource.Tooltip"));
		removeLocal_ = new QPushButton(uiText("Feeds.Sync.Remove"), syncControls_);
		nudgeMinus_ = new QPushButton(QString::fromUtf8("−"), syncControls_);
		nudgePlus_ = new QPushButton("+", syncControls_);
		nudgeMinus_->setToolTip(uiText("Feeds.Sync.Nudge.Tooltip"));
		nudgePlus_->setToolTip(uiText("Feeds.Sync.Nudge.Tooltip"));
		nudgeMinus_->setFixedWidth(28);
		nudgePlus_->setFixedWidth(28);
		nudgeLabel_ = new QLabel(syncControls_);
		controls->addWidget(autoSync_);
		controls->addWidget(syncAll_);
		controls->addStretch(1);
		controls->addWidget(addLocal_);
		controls->addWidget(removeLocal_);
		controls->addWidget(nudgeMinus_);
		controls->addWidget(nudgeLabel_);
		controls->addWidget(nudgePlus_);
		layout->addWidget(syncControls_);
		syncControls_->hide();
		connect(autoSync_, &QCheckBox::clicked, this, [this](bool on) {
			const QString group = selectedGroup();
			if (!group.isEmpty())
				sync_groups_set_auto(group.toUtf8().constData(), on);
			showSyncGroups();
		});
		connect(syncAll_, &QPushButton::clicked, this, [this] {
			const QString group = selectedGroup();
			if (!group.isEmpty())
				sync_groups_sync_now(group.toUtf8().constData());
		});
		connect(addLocal_, &QPushButton::clicked, this, [this] { addLocalMember(); });
		connect(removeLocal_, &QPushButton::clicked, this, [this] {
			const struct ctd_sync_member_view *member = selectedLocalView();
			if (member)
				sync_groups_remove_local_uuid(member->uuid); /* also for a source that is gone */
			showSyncGroups();
		});
		connect(nudgeMinus_, &QPushButton::clicked, this, [this] { nudgeSelected(-1); });
		connect(nudgePlus_, &QPushButton::clicked, this, [this] { nudgeSelected(1); });
		connect(sync_, &QTreeWidget::itemSelectionChanged, this, [this] { updateSyncControls(); });

		/* F6: CTD Relay's feed timing (API §19), read-only, asked for only while this panel shows */
		timingLabel_ = ctd::eyebrow(uiText("Feeds.Timing"), this);
		layout->addWidget(timingLabel_);
		timing_ = new QTreeWidget(this);
		timing_->setColumnCount(6);
		timing_->setHeaderLabels({uiText("Feeds.Timing.Column.Feed"), uiText("Feeds.Timing.Column.Online"),
					  uiText("Feeds.Timing.Column.Transit"), uiText("Feeds.Timing.Column.Jitter"),
					  uiText("Feeds.Timing.Column.Fps"), uiText("Feeds.Timing.Column.Timecode")});
		timing_->setRootIsDecorated(false);
		timing_->setMaximumHeight(110);
		timing_->header()->setStretchLastSection(false);
		timing_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
		timing_->header()->setFont(ctd::font(ctd::Face::Mono, 10, QFont::Bold, true, 1.0));
		layout->addWidget(timing_);
		timingNote_ = new QLabel(this);
		timingNote_->setWordWrap(true);
		layout->addWidget(timingNote_);
		timingLabel_->hide();
		timing_->hide();
		timingNote_->hide();
		auto *syncTimer = new QTimer(this);
		connect(syncTimer, &QTimer::timeout, this, [this] { showSyncGroups(); });
		syncTimer->start(500);

		connect(profile_, QOverload<int>::of(&QComboBox::activated), this, [this](int) { switchProfile(); });
		connect(manage, &QPushButton::clicked, this, [this] {
			ctd_servers_dialog_open();
			loadProfiles();
		});
		connect(addAll_, &QPushButton::clicked, this, [this] { addAllLive(); });
		connect(autoAdd_, &QCheckBox::toggled, this, [this](bool) {
			saveAutoAdd();
			updatePoller(); /* auto-add works while the dock is hidden */
		});
		connect(autoScene_, QOverload<int>::of(&QComboBox::activated), this, [this](int) { saveAutoAdd(); });
		connect(createPath_, &QPushButton::clicked, this, [this] { createPath(); });
		connect(table_, &QTableWidget::customContextMenuRequested, this,
			[this](const QPoint &pos) { rowMenu(pos); });
		connect(table_, &QTableWidget::cellDoubleClicked, this, [this](int row, int) {
			const std::string name = rowName(row);
			if (!name.empty())
				addToScene(name, currentScene(), 0, 0, 0);
		});

		auto *timer = new QTimer(this);
		connect(timer, &QTimer::timeout, this, [this] { refresh(); });
		timer->start(1000);
		loadProfiles();
		/* a profile added, changed or removed anywhere (Feed servers…) shows here at once */
		servers_watch(serversChanged, this);
	}

	~FeedsDock() override
	{
		servers_unwatch(serversChanged, this);
		mtx_poller_release(poller_);
	}

private:
	/* ------------------------------------------------------- profiles -- */

	static void serversChanged(void *param, const char *)
	{
		QPointer<FeedsDock> self = static_cast<FeedsDock *>(param);
		QMetaObject::invokeMethod(
			qApp,
			[self] {
				if (self)
					self->loadProfiles();
			},
			Qt::QueuedConnection);
	}

	void loadProfiles()
	{
		const QString keep = profile_->currentData().toString();
		profile_->clear();
		int select = -1;
		for (size_t i = 0; i < servers_count(); i++) {
			struct ctd_server s;
			if (!servers_get_index(i, &s))
				continue;
			profile_->addItem(QString("%1 (%2)").arg(qs(s.name), qs(s.host)), qs(s.id));
			profile_->setItemData(profile_->count() - 1, qs(s.host), kHostRole);
			if (qs(s.id) == keep || (keep.isEmpty() && s.is_default))
				select = profile_->count() - 1;
			ctd_server_free(&s);
		}
		if (select < 0 && profile_->count())
			select = 0;
		profile_->setCurrentIndex(select);
		switchProfile();
	}

	void switchProfile()
	{
		const std::string id = profile_->currentData().toString().toStdString();
		if (id == profileId_)
			return;
		profileId_ = id;
		mtx_poller_release(poller_);
		poller_ = nullptr;
		updatePoller();
		lastSeq_ = 0;
		autoSeq_ = 0;
		seenLive_.clear();
		seenInit_ = false;
		history_.clear();
		table_->setRowCount(0);
		loadAutoAdd();
		refresh();
	}

	/* The profile's poller asks its MediaMTX API every 2 s. The dock holds it only while it shows, or while H13
	 * auto-add is on (that works hidden), so a CTD OBS that never uses a feed server never asks one. CTD Live Sources
	 * hold their own. */
	void updatePoller()
	{
		const bool want = !profileId_.empty() && (isVisible() || autoAdd_->isChecked());
		if (want && !poller_) {
			poller_ = mtx_poller_acquire(profileId_.c_str());
			lastSeq_ = 0;
			autoSeq_ = 0;
		} else if (!want && poller_) {
			mtx_poller_release(poller_);
			poller_ = nullptr;
		}
	}

	void showEvent(QShowEvent *event) override
	{
		QWidget::showEvent(event);
		updatePoller();
		refresh();
	}

	void hideEvent(QHideEvent *event) override
	{
		QWidget::hideEvent(event);
		updatePoller();
		ms_set_timing_interest(MS_TIMING_WANT_DOCK, false); /* F6: CTD Relay measures only while asked */
	}

	/* ------------------------------------------------------- H13 auto-add -- */

	/* feeds.json, in CTD OBS's CTD settings folder or the plugin's own config folder (ctd-settings.c, which makes the
	 * folder). Before the dock was renamed it was hub.json, which is copied once (and left for an older plugin). */
	static char *feedsConfigFile()
	{
		char *file = ctd_settings_path("feeds.json");
		char *old = ctd_settings_path("hub.json");
		if (file && old && !os_file_exists(file) && os_file_exists(old)) {
			if (os_copyfile(old, file) == 0)
				blog(LOG_INFO, "[CTD] feeds: settings moved from hub.json to feeds.json");
			else
				blog(LOG_WARNING, "[CTD] feeds: couldn't copy hub.json to feeds.json");
		}
		bfree(old);
		return file;
	}

	void fillScenes(const QString &keep)
	{
		autoScene_->clear();
		struct obs_frontend_source_list scenes = {};
		obs_frontend_get_scenes(&scenes);
		for (size_t i = 0; i < scenes.sources.num; i++)
			autoScene_->addItem(qs(obs_source_get_name(scenes.sources.array[i])));
		obs_frontend_source_list_free(&scenes);
		const int at = autoScene_->findText(keep);
		if (at >= 0)
			autoScene_->setCurrentIndex(at);
		else if (!keep.isEmpty()) {
			autoScene_->insertItem(0, keep); /* a scene from another collection */
			autoScene_->setCurrentIndex(0);
		}
	}

	void loadAutoAdd()
	{
		char *file = feedsConfigFile();
		obs_data_t *root = file ? obs_data_create_from_json_file_safe(file, "bak") : nullptr;
		bfree(file);
		obs_data_t *profiles = root ? obs_data_get_obj(root, "profiles") : nullptr;
		obs_data_t *mine = profiles ? obs_data_get_obj(profiles, profileId_.c_str()) : nullptr;
		autoAdd_->blockSignals(true);
		autoAdd_->setChecked(mine && obs_data_get_bool(mine, "auto_add"));
		autoAdd_->blockSignals(false);
		fillScenes(mine ? qs(obs_data_get_string(mine, "scene")) : QString());
		obs_data_release(mine);
		obs_data_release(profiles);
		obs_data_release(root);

		struct ctd_server s;
		const bool found = servers_get(profileId_.c_str(), &s);
		createPath_->setVisible(found && s.allow_writes);
		if (found)
			ctd_server_free(&s);
	}

	void saveAutoAdd()
	{
		char *file = feedsConfigFile();
		if (!file)
			return;
		obs_data_t *root = obs_data_create_from_json_file_safe(file, "bak");
		if (!root)
			root = obs_data_create();
		obs_data_t *profiles = obs_data_get_obj(root, "profiles");
		if (!profiles) {
			profiles = obs_data_create();
			obs_data_set_obj(root, "profiles", profiles);
		}
		obs_data_t *mine = obs_data_create();
		obs_data_set_bool(mine, "auto_add", autoAdd_->isChecked());
		obs_data_set_string(mine, "scene", autoScene_->currentText().toUtf8().constData());
		obs_data_set_obj(profiles, profileId_.c_str(), mine);
		obs_data_save_json_safe(root, file, "tmp", "bak");
		obs_data_release(mine);
		obs_data_release(profiles);
		obs_data_release(root);
		bfree(file);
	}

	/* A path that goes live after the dock has seen the server once gets a source in the chosen scene, unless OBS
	 * already reads it. Never removes anything. */
	void autoAdd(const struct mtx_poll_snapshot &snap)
	{
		if (snap.status != MTX_API_OK)
			return;
		std::set<std::string> live;
		for (size_t i = 0; i < snap.count; i++) {
			if (snap.items[i].live)
				live.insert(snap.items[i].name);
		}
		if (!seenInit_) {
			seenLive_ = live; /* what was live already isn't new */
			seenInit_ = true;
			return;
		}
		std::vector<std::string> fresh;
		for (const std::string &name : live) {
			if (!seenLive_.count(name))
				fresh.push_back(name);
		}
		seenLive_ = live;
		if (fresh.empty() || !autoAdd_->isChecked() || autoScene_->currentText().isEmpty())
			return;
		inObs_ = findInObs();
		for (const std::string &name : fresh) {
			if (inObs_.count(name))
				continue;
			obs_source_t *scene = obs_get_source_by_name(autoScene_->currentText().toUtf8().constData());
			if (!scene)
				return;
			blog(LOG_INFO, "[CTD] feeds: '%s' went live; adding it to '%s'", name.c_str(),
			     obs_source_get_name(scene));
			addToScene(name, scene, 0, 0, 0);
			inObs_ = findInObs();
		}
	}

	/* ------------------------------------------------- H8 config writes -- */

	/* the profile's API, for a write; false (and says why) when the profile doesn't allow writes */
	bool writeTarget(std::string &host, int &port, bool &tls, std::string &user, std::string &pass,
			 std::string &token)
	{
		struct ctd_server s;
		if (!servers_get(profileId_.c_str(), &s))
			return false;
		char api_host[256];
		const bool ok = s.allow_writes && ctd_server_api_address(&s, api_host, sizeof(api_host), &port, &tls);
		if (ok) {
			host = api_host;
			user = s.api_user;
			pass = s.api_pass;
			token = s.api_token;
		} else {
			action_->setText(uiText(s.allow_writes ? "Feeds.NoApiUrl" : "Feeds.NoWrites"));
		}
		ctd_server_free(&s);
		return ok;
	}

	/* runs one write off the UI thread; the outcome lands in the action line and the log */
	template<typename Call> void runWrite(const QString &doing, const QString &done, Call call)
	{
		std::string host, user, pass, token;
		int port = 0;
		bool tls = false;
		if (!writeTarget(host, port, tls, user, pass, token))
			return;
		action_->setText(doing);
		QPointer<QLabel> label = action_;
		QPointer<FeedsDock> self = this;
		ctd::workers::run([=] {
			const struct mtx_api_server api = {
				host.c_str(), port,          user.c_str(), pass.c_str(), ctd::workers::interrupt,
				nullptr,      token.c_str(), tls};
			const enum mtx_api_status status = call(api);
			if (ctd::workers::stopping())
				return; /* the module is unloading: nothing goes back to the UI */
			const QString text = status == MTX_API_OK             ? done
					     : status == MTX_API_UNAUTHORIZED ? uiText("Feeds.Write.Unauthorized")
					     : status == MTX_API_NOT_FOUND    ? uiText("Feeds.Write.NotFound")
									      : uiText("Feeds.Write.Failed");
			blog(status == MTX_API_OK ? LOG_INFO : LOG_WARNING, "[CTD] feeds: %s %s",
			     done.toUtf8().constData(), status == MTX_API_OK ? "(done)" : "(failed)");
			QMetaObject::invokeMethod(
				qApp,
				[label, self, text] {
					if (label)
						label->setText(text);
					if (self)
						mtx_poller_refresh(self->poller_);
				},
				Qt::QueuedConnection);
		});
	}

	void kickPublisher(const std::string &path)
	{
		const auto info = publishers_.find(path);
		if (info == publishers_.end() || info->second.second.empty())
			return;
		if (QMessageBox::question(this, uiText("Common.DialogTitle"),
					  uiText("Feeds.Kick.Question").arg(QString::fromStdString(path))) !=
		    QMessageBox::Yes)
			return;
		const std::string type = info->second.first, id = info->second.second;
		runWrite(uiText("Feeds.Kick.Doing").arg(QString::fromStdString(path)),
			 uiText("Feeds.Kick.Done").arg(QString::fromStdString(path)),
			 [type, id](const struct mtx_api_server &api) {
				 return mtx_api_kick(&api, type.c_str(), id.c_str());
			 });
	}

	void removePath(const std::string &path)
	{
		if (QMessageBox::question(this, uiText("Common.DialogTitle"),
					  uiText("Feeds.Remove.Question").arg(QString::fromStdString(path))) !=
		    QMessageBox::Yes)
			return;
		runWrite(uiText("Feeds.Remove.Doing").arg(QString::fromStdString(path)),
			 uiText("Feeds.Remove.Done").arg(QString::fromStdString(path)),
			 [path](const struct mtx_api_server &api) { return mtx_api_delete_path(&api, path.c_str()); });
	}

	void createPath()
	{
		bool ok = false;
		const QString name = QInputDialog::getText(this, uiText("Common.DialogTitle"),
							   uiText("Feeds.Create.Prompt"), QLineEdit::Normal, QString(),
							   &ok)
					     .trimmed();
		if (!ok || name.isEmpty())
			return;
		const std::string path = name.toStdString();
		if (!mtx_path_name_valid(path.c_str())) {
			action_->setText(uiText("Feeds.Create.Invalid"));
			return;
		}
		runWrite(uiText("Feeds.Create.Doing").arg(name), uiText("Feeds.Create.Done").arg(name),
			 [path](const struct mtx_api_server &api) {
				 return mtx_api_add_path(&api, path.c_str(), false);
			 });
	}

	/* ----------------------------------------------------------- view -- */

	std::map<std::string, InObs> findInObs()
	{
		struct Find {
			std::string profile;
			std::string host; /* a source on "Custom" with the profile's address counts too */
			long long port;
			std::map<std::string, InObs> byPath;
			std::map<std::string, std::string> sourceToPath;
		} find{profileId_, "", 0, {}, {}};
		struct ctd_server profile;
		if (servers_get(profileId_.c_str(), &profile)) {
			find.host = profile.host;
			find.port = profile.srt_port;
			ctd_server_free(&profile);
		}

		obs_enum_sources(
			[](void *param, obs_source_t *source) {
				auto *f = static_cast<Find *>(param);
				const char *id = obs_source_get_unversioned_id(source);
				if (strcmp(id, "ctd_live_source") != 0 && strcmp(id, "ctd_live_audio_source") != 0)
					return true;
				obs_data_t *settings = obs_source_get_settings(source);
				const std::string server = obs_data_get_string(settings, "server");
				const std::string path = obs_data_get_string(settings, "path");
				const bool same_address = server.empty() && !f->host.empty() &&
							  f->host == obs_data_get_string(settings, "host") &&
							  f->port == obs_data_get_int(settings, "port");
				obs_data_release(settings);
				if ((server == f->profile || same_address) && !path.empty()) {
					InObs &in = f->byPath[path];
					if (in.source.empty())
						in.source = obs_source_get_name(source);
					f->sourceToPath[obs_source_get_name(source)] = path;
				}
				return true;
			},
			&find);

		auto scan = [](void *param, obs_source_t *scene_source) {
			auto *f = static_cast<Find *>(param);
			obs_scene_t *scene = obs_scene_from_source(scene_source);
			for (const auto &[source, path] : f->sourceToPath) {
				if (obs_scene_find_source_recursive(scene, source.c_str()))
					f->byPath[path].scenes.insert(obs_source_get_name(scene_source));
			}
			return true;
		};
		obs_enum_scenes(scan, &find);
		obs_enum_canvases(
			[](void *param, obs_canvas_t *canvas) {
				obs_canvas_t *main_canvas = obs_get_main_canvas();
				const bool is_main = canvas == main_canvas;
				obs_canvas_release(main_canvas);
				if (!is_main) /* the main canvas's scenes came from obs_enum_scenes */
					obs_canvas_enum_scenes(
						canvas,
						[](void *p, obs_source_t *s) {
							auto *f = static_cast<Find *>(p);
							obs_scene_t *scene = obs_scene_from_source(s);
							for (const auto &[source, path] : f->sourceToPath) {
								if (obs_scene_find_source_recursive(scene,
												    source.c_str()))
									f->byPath[path].scenes.insert(
										obs_source_get_name(s));
							}
							return true;
						},
						param);
				return true;
			},
			&find);
		return find.byPath;
	}

	void refresh()
	{
		if (!poller_)
			return;
		struct mtx_poll_snapshot snap;
		mtx_poller_snapshot(poller_, &snap);
		/* H13 works while the dock is hidden; the table only while it shows */
		if (snap.seq != autoSeq_) {
			autoSeq_ = snap.seq;
			autoAdd(snap);
		}
		/* D2: an issue raised or cleared redraws too */
		const uint64_t issueSeq = issues_seq();
		if (issueSeq != lastIssueSeq_) {
			lastIssueSeq_ = issueSeq;
			lastSeq_ = 0;
		}
		if (!isVisible() || snap.seq == lastSeq_) {
			mtx_poll_snapshot_free(&snap);
			return;
		}
		lastSeq_ = snap.seq;
		showStatus(snap);
		struct issue_list issues;
		issues_get(&issues);
		showIssues(issues);

		const std::string selected = rowName(table_->currentRow());
		const std::map<std::string, InObs> inObs = findInObs();
		inObs_ = inObs;
		live_.clear();
		publishers_.clear();
		std::set<std::string> listed;

		table_->setRowCount(0);
		for (size_t i = 0; i < snap.count; i++) {
			const struct mtx_stream &s = snap.items[i];
			listed.insert(s.name);
			publishers_[s.name] = {s.publisher ? s.publisher : "", s.publisher_id ? s.publisher_id : ""};
			std::deque<double> &h = history_[s.name];
			h.push_back(s.live ? s.bitrate_kbps : 0.0);
			while ((int)h.size() > kHistory)
				h.pop_front();
			if (s.live)
				live_.push_back(s.name);

			const int row = table_->rowCount();
			table_->insertRow(row);
			auto *dot = new QTableWidgetItem(s.live ? "●" : "○");
			dot->setForeground(s.live ? ctd::magenta() : ctd::inkMuted()); /* magenta: on air */
			dot->setToolTip(uiText(s.live ? "Feeds.Live" : "Feeds.NothingPublishing"));
			table_->setItem(row, ColLive, dot);
			table_->setItem(row, ColName, new QTableWidgetItem(qs(s.name)));
			QString publisher = protocolName(qs(s.publisher));
			if (s.has_link && s.remote && *s.remote)
				publisher += " · " + qs(s.remote);
			table_->setItem(row, ColPublisher, new QTableWidgetItem(publisher));
			table_->setItem(row, ColTracks, new QTableWidgetItem(qs(s.tracks)));
			table_->setCellWidget(row, ColBitrate, new Sparkline(h, table_));
			QString link;
			if (s.has_link) {
				link = uiText("Feeds.Link")
					       .arg((int)std::lround(s.rtt_ms))
					       .arg(s.loss_percent, 0, 'f', 1);
				auto *item = new QTableWidgetItem(link);
				item->setToolTip(uiText("Feeds.Link.Tooltip")
							 .arg(s.rtt_ms, 0, 'f', 1)
							 .arg(s.loss_percent, 0, 'f', 2)
							 .arg(s.retransmits)
							 .arg(s.dropped)
							 .arg(s.receive_mbps, 0, 'f', 2)
							 .arg(s.link_capacity_mbps, 0, 'f', 1));
				if (s.loss_percent >= 2.0)
					item->setForeground(ctd::magenta());
				table_->setItem(row, ColLink, item);
			}
			const auto in = inObs.find(s.name);
			table_->setItem(row, ColInObs,
					new QTableWidgetItem(inObsText(in == inObs.end() ? nullptr : &in->second)));
			issueBadge(row, s.name, issues);
			if (s.name == selected)
				table_->selectRow(row);
		}

		/* the bitrate history of paths the server no longer lists goes (names can change with every reconnect) */
		if (snap.status == MTX_API_OK) {
			for (auto it = history_.begin(); it != history_.end();)
				it = listed.count(it->first) ? std::next(it) : history_.erase(it);
		}

		/* H14: paths CTD sources read that the server no longer lists */
		if (snap.status == MTX_API_OK) {
			for (const auto &[path, in] : inObs) {
				if (listed.count(path))
					continue;
				const int row = table_->rowCount();
				table_->insertRow(row);
				auto *dot = new QTableWidgetItem("✕");
				dot->setForeground(ctd::tallyRed());
				dot->setToolTip(uiText("Feeds.PathNotOnServer"));
				table_->setItem(row, ColLive, dot);
				table_->setItem(row, ColName, new QTableWidgetItem(QString::fromStdString(path)));
				auto *gone = new QTableWidgetItem(uiText("Feeds.PathNotOnServer"));
				gone->setForeground(ctd::tallyRed());
				table_->setItem(row, ColPublisher, gone);
				table_->setItem(row, ColInObs, new QTableWidgetItem(inObsText(&in)));
				issueBadge(row, path.c_str(), issues);
			}
		}
		addAll_->setEnabled(!live_.empty());
		issue_list_free(&issues);
		mtx_poll_snapshot_free(&snap);
	}

	static QColor severityColor(enum issue_severity severity)
	{
		/* critical: tally red (the issue's title says what); warning: magenta; info: cyan */
		return severity == ISSUE_CRITICAL  ? ctd::tallyRed()
		       : severity == ISSUE_WARNING ? ctd::magenta()
						   : ctd::cyan();
	}

	/* the issues about this stream's path (or a source reading it), as "⚠ 2" in the worst one's colour */
	void issueBadge(int row, const char *path, const struct issue_list &issues)
	{
		int count = 0;
		enum issue_severity worst = ISSUE_INFO;
		QStringList titles;
		for (size_t i = 0; i < issues.count; i++) {
			const struct issue &x = issues.items[i];
			if (strcmp(x.path, path) != 0 || (*x.server_id && x.server_id != profileId_))
				continue;
			count++;
			worst = std::max(worst, x.severity);
			titles << qs(x.title);
		}
		if (!count)
			return;
		auto *item = new QTableWidgetItem(QString("⚠ %1").arg(count));
		item->setForeground(severityColor(worst));
		item->setToolTip(titles.join("\n"));
		table_->setItem(row, ColIssues, item);
	}

	/* D4: one fix, off the UI thread (a kick talks to the server); the outcome in the action line */
	void applyFix(const QString &issue, const QString &action)
	{
		action_->setText(uiText("Feeds.Applying"));
		QPointer<QLabel> label = action_;
		const std::string issueId = issue.toStdString(), actionId = action.toStdString();
		ctd::workers::run([label, issueId, actionId] {
			char message[256], url[512];
			issues_apply(issueId.c_str(), actionId.c_str(), message, sizeof(message), url, sizeof(url));
			if (ctd::workers::stopping())
				return;
			const QString text = QString::fromUtf8(message), link = QString::fromUtf8(url);
			QMetaObject::invokeMethod(
				qApp,
				[label, text, link] {
					if (!link.isEmpty())
						QApplication::clipboard()->setText(link);
					if (label)
						label->setText(link.isEmpty() ? text
									      : text + " " + uiText("Feeds.Copied"));
				},
				Qt::QueuedConnection);
		});
	}

	/* S15, F6: rebuilt twice a second; the groups stay expanded and the selection is kept */
	void showSyncGroups()
	{
		if (!isVisible()) {
			ms_set_timing_interest(MS_TIMING_WANT_DOCK, false);
			return;
		}
		std::vector<struct ctd_sync_group_view> groups(16);
		const size_t count = sync_groups_snapshot(groups.data(), groups.size());
		syncLabel_->setVisible(count > 0);
		sync_->setVisible(count > 0);
		syncControls_->setVisible(count > 0);
		/* feed timing only while the panel shows: asking is what makes CTD Relay measure */
		ms_set_timing_interest(MS_TIMING_WANT_DOCK, count > 0);
		showTiming(count > 0);
		if (!count) {
			sync_->clear();
			syncGroups_.clear();
			return;
		}
		/* the selection, by group and source name, survives the rebuild */
		QString pickedGroup, pickedSource;
		if (QTreeWidgetItem *item = sync_->currentItem()) {
			pickedGroup = item->data(0, Qt::UserRole).toString();
			pickedSource = item->data(0, Qt::UserRole + 1).toString();
		}
		syncGroups_.assign(groups.begin(), groups.begin() + (long)count);
		const QSignalBlocker blocker(sync_);
		sync_->clear();
		QTreeWidgetItem *reselect = nullptr;
		for (size_t g = 0; g < count; g++) {
			const struct ctd_sync_group_view &v = groups[g];
			auto *top = new QTreeWidgetItem(sync_);
			const QString groupName = QString::fromUtf8(v.name);
			top->setText(0, groupName);
			top->setData(0, Qt::UserRole, groupName);
			bool lost = false, locked = true;
			for (int m = 0; m < v.count; m++) {
				if (v.members[m].kind == SYNC_KIND_LOCAL)
					continue;
				lost |= sync_state_lost(v.members[m].state);
				locked &= v.members[m].state == SYNC_LOCKED;
			}
			QString state = uiText(lost     ? "Feeds.Sync.Lost"
					       : locked ? "Feeds.Sync.Locked"
							: "Feeds.Sync.Working");
			if (v.pending)
				state += " · " + uiText("Feeds.Sync.Pending").arg(v.pending);
			top->setText(1, state);
			top->setText(2, v.mode == SYNC_FIXED_LATENCY
						? uiText("Feeds.Sync.Fixed").arg(v.fixed_latency_ms)
						: uiText("Feeds.Sync.AlignToSlowest"));
			top->setText(3, v.auto_sync ? uiText("Feeds.Sync.AutoOn") : QString());
			top->setText(4, uiText("Feeds.Sync.Max").arg(v.max_delay_ms));
			if (lost)
				top->setForeground(1, ctd::magenta());
			else if (v.pending)
				top->setForeground(1, ctd::cyan());
			if (pickedSource.isEmpty() && groupName == pickedGroup)
				reselect = top;
			for (int m = 0; m < v.count; m++) {
				const struct ctd_sync_member_view &mv = v.members[m];
				const bool local = mv.kind == SYNC_KIND_LOCAL;
				auto *item = new QTreeWidgetItem(top);
				const QString source = QString::fromUtf8(mv.source);
				item->setData(0, Qt::UserRole, groupName);
				item->setData(0, Qt::UserRole + 1, source);
				item->setData(0, Qt::UserRole + 2, local);
				item->setText(
					0, source + (mv.reference ? " " + uiText("Feeds.Sync.Reference") : QString()) +
						   (local ? " " + uiText("Feeds.Sync.LocalTag") : QString()));
				const QString why = reasonText(mv.reason);
				item->setText(1, local ? why : sync_state_name(mv.state));
				item->setToolTip(1, why.isEmpty() ? QString() : why);
				if (!local && !why.isEmpty())
					item->setToolTip(0, why);
				item->setText(2, local            ? uiText("Feeds.Sync.Nudge").arg(mv.nudge_ms)
						 : mv.timecode[0] ? QString::fromUtf8(mv.timecode)
								  : QString("—"));
				item->setText(3,
					      local ? QString("—") : uiText("Common.Ms").arg(mv.offset_ms, 0, 'f', 0));
				QString delay = uiText("Common.Ms").arg(mv.delay_ms, 0, 'f', 0);
				if (mv.pending)
					delay += QString::fromUtf8(" → ") + uiText("Common.Ms").arg(mv.pending_ms);
				if (mv.at_limit)
					delay += " " + uiText("Feeds.Sync.AtLimit");
				item->setText(4, delay);
				if (sync_state_lost(mv.state) || mv.at_limit)
					item->setForeground(1, ctd::magenta());
				if (mv.pending)
					item->setForeground(4, ctd::cyan());
				if (groupName == pickedGroup && source == pickedSource)
					reselect = item;
			}
			top->setExpanded(true);
		}
		if (!reselect)
			reselect = sync_->topLevelItem(0);
		sync_->setCurrentItem(reselect);
		updateSyncControls();
	}

	/* why a member isn't measured, for people (sync-plan.h) */
	static QString reasonText(enum sync_reason reason)
	{
		switch (reason) {
		case SYNC_REASON_LOCAL_LINE:
			return uiText("Feeds.Sync.Reason.Local");
		case SYNC_REASON_LOCAL_BY_HAND:
			return uiText("Feeds.Sync.Reason.ByHand");
		case SYNC_REASON_TIMECODE_OFF:
			return uiText("Feeds.Sync.Reason.TimecodeOff");
		case SYNC_REASON_NO_TIMECODE:
			return uiText("Feeds.Sync.Reason.NoTimecode");
		case SYNC_REASON_RELAY_SEES_NONE:
			return uiText("Feeds.Sync.Reason.RelaySeesNone");
		case SYNC_REASON_RELAY_SEES_SEI:
			return uiText("Feeds.Sync.Reason.RelaySeesSei");
		case SYNC_REASON_FEED_OFFLINE:
			return uiText("Feeds.Sync.Reason.FeedOffline");
		case SYNC_REASON_NONE:
			break;
		}
		return QString();
	}

	/* the group the selection is in, and the selected local member's name (empty when not a local member) */
	QString selectedGroup() const
	{
		QTreeWidgetItem *item = sync_->currentItem();
		return item ? item->data(0, Qt::UserRole).toString() : QString();
	}

	QString selectedLocal() const
	{
		QTreeWidgetItem *item = sync_->currentItem();
		return item && item->data(0, Qt::UserRole + 2).toBool() ? item->data(0, Qt::UserRole + 1).toString()
									: QString();
	}

	const struct ctd_sync_group_view *groupView(const QString &name) const
	{
		for (const auto &v : syncGroups_)
			if (QString::fromUtf8(v.name) == name)
				return &v;
		return nullptr;
	}

	void updateSyncControls()
	{
		const struct ctd_sync_group_view *v = groupView(selectedGroup());
		autoSync_->setEnabled(v != nullptr);
		autoSync_->setChecked(v && v->auto_sync);
		syncAll_->setEnabled(v && v->pending > 0);
		syncAll_->setText(v && v->pending ? uiText("Feeds.Sync.SyncAllCount").arg(v->pending)
						  : uiText("Feeds.Sync.SyncAll"));
		addLocal_->setEnabled(v != nullptr);
		const QString local = selectedLocal();
		const struct ctd_sync_member_view *member = nullptr;
		for (int m = 0; v && m < v->count; m++)
			if (v->members[m].kind == SYNC_KIND_LOCAL && QString::fromUtf8(v->members[m].source) == local)
				member = &v->members[m];
		removeLocal_->setVisible(member != nullptr);
		nudgeMinus_->setVisible(member != nullptr);
		nudgePlus_->setVisible(member != nullptr);
		nudgeLabel_->setVisible(member != nullptr);
		if (member)
			nudgeLabel_->setText(uiText("Feeds.Sync.Nudge").arg(member->nudge_ms));
	}

	/* the selected local member in the last snapshot, or nullptr */
	const struct ctd_sync_member_view *selectedLocalView() const
	{
		const struct ctd_sync_group_view *v = groupView(selectedGroup());
		const QString local = selectedLocal();
		for (int m = 0; v && !local.isEmpty() && m < v->count; m++)
			if (v->members[m].kind == SYNC_KIND_LOCAL && QString::fromUtf8(v->members[m].source) == local)
				return &v->members[m];
		return nullptr;
	}

	void nudgeSelected(int direction)
	{
		const struct ctd_sync_member_view *member = selectedLocalView();
		if (member) {
			const int step = member->nudge_step > 0 ? member->nudge_step : 10;
			sync_groups_nudge_uuid(member->uuid, member->nudge_ms + direction * step);
		}
		showSyncGroups(); /* the nudge is in the running member already: a second click builds on it */
	}

	/* "Add source…": the scene collection's other sources with a picture or sound */
	void addLocalMember()
	{
		const QString group = selectedGroup();
		if (group.isEmpty())
			return;
		char *names = sync_groups_local_candidates();
		const QStringList list = QString::fromUtf8(names).split('\n', Qt::SkipEmptyParts);
		bfree(names);
		QMenu menu(this);
		if (list.isEmpty())
			menu.addAction(uiText("Feeds.Sync.AddSource.None"))->setEnabled(false);
		for (const QString &name : list) {
			menu.addAction(name, [this, group, name] {
				char error[256] = "";
				if (!sync_groups_add_local(group.toUtf8().constData(), name.toUtf8().constData(), error,
							   sizeof(error)))
					QMessageBox::warning(this, uiText("Feeds.Sync.AddSource"),
							     QString::fromUtf8(error));
				showSyncGroups();
			});
		}
		menu.exec(addLocal_->mapToGlobal(QPoint(0, addLocal_->height())));
	}

	/* F6: CTD Relay's feed timing for the dock's profile, or why there is none */
	void showTiming(bool shown)
	{
		timingLabel_->setVisible(shown);
		if (!shown) {
			timing_->hide();
			timingNote_->hide();
			return;
		}
		auto *t = static_cast<struct relay_timing *>(bzalloc(sizeof(struct relay_timing)));
		enum ms_timing_status status;
		char profile[64];
		ms_feed_timing(t, &status, profile, sizeof(profile));
		QString note;
		switch (status) {
		case MS_TIMING_IDLE:
			note = uiText("Feeds.Timing.Waiting");
			break;
		case MS_TIMING_NOT_CONNECTED:
			note = uiText("Feeds.Timing.NotConnected");
			break;
		case MS_TIMING_OLD_RELAY:
			note = uiText("Feeds.Timing.OldRelay");
			break;
		case MS_TIMING_NO_SCOPE:
			note = uiText("Feeds.Timing.NoScope");
			break;
		case MS_TIMING_FAILED:
			note = uiText("Feeds.Timing.Failed");
			break;
		case MS_TIMING_OK:
			if (!t->enabled)
				note = uiText("Feeds.Timing.Off");
			break;
		}
		const bool table = status == MS_TIMING_OK && t->enabled;
		timing_->setVisible(table);
		timingNote_->setVisible(!note.isEmpty());
		timingNote_->setText(note);
		if (table) {
			timing_->clear();
			for (int i = 0; i < t->count; i++) {
				const struct relay_feed_timing &f = t->feeds[i];
				auto *item = new QTreeWidgetItem(timing_);
				item->setText(0, f.name[0] ? QString::fromUtf8(f.name) : QString::fromUtf8(f.id));
				item->setText(1, uiText(f.online ? "Feeds.Timing.Yes" : "Feeds.Timing.No"));
				const bool numbers = f.has_numbers;
				item->setText(2, numbers ? uiText("Common.Ms").arg(f.transit_ms, 0, 'f', 0)
							 : QString("—"));
				item->setText(3,
					      numbers ? uiText("Common.Ms").arg(f.jitter_ms, 0, 'f', 1) : QString("—"));
				item->setText(4, numbers ? QString::number(f.fps, 'f', 2) : QString("—"));
				item->setText(5, f.timecode[0] ? QString::fromUtf8(f.timecode) : QString("—"));
				if (!f.online)
					item->setForeground(1, ctd::inkMuted());
			}
		}
		bfree(t);
	}

	/* D2: the issues panel, newest first */
	void showIssues(const struct issue_list &issues)
	{
		issues_->clear();
		for (size_t i = 0; i < issues.count; i++) {
			const struct issue &x = issues.items[i];
			const QString since = QDateTime::fromMSecsSinceEpoch(x.first_seen_ms).toString("HH:mm:ss");
			QString label = QString("%1  %2").arg(since, qs(x.title));
			if (x.action_count)
				label += QString("  ▸ %1").arg(qs(x.actions[0].label));
			auto *item = new QListWidgetItem(label, issues_);
			item->setForeground(x.applied_fix ? ctd::inkMuted() : severityColor(x.severity));
			item->setToolTip(qs(x.cause) +
					 (x.action_count ? "\n\n" + uiText("Feeds.Issue.FixHint") : QString()));
			/* D4: what the item can do */
			QStringList actions;
			for (int a = 0; a < x.action_count; a++)
				actions << QString("%1\t%2").arg(qs(x.actions[a].id), qs(x.actions[a].label));
			item->setData(Qt::UserRole, qs(x.id));
			item->setData(Qt::UserRole + 1, actions);
		}
		if (!issues.count)
			new QListWidgetItem(uiText("Feeds.NoIssues"), issues_);
	}

	static QString inObsText(const InObs *in)
	{
		if (!in)
			return "";
		QStringList scenes;
		for (const std::string &scene : in->scenes)
			scenes << QString::fromStdString(scene);
		return scenes.isEmpty() ? uiText("Feeds.InObsNoScene") : scenes.join(", ");
	}

	void showStatus(const struct mtx_poll_snapshot &snap)
	{
		size_t live = 0;
		for (size_t i = 0; i < snap.count; i++)
			live += snap.items[i].live;
		switch (snap.status) {
		case MTX_API_OK:
			status_->setText(
				uiText("Feeds.Status.Connected")
					.arg(*snap.version ? QString(" · MediaMTX %1").arg(qs(snap.version)) : "")
					.arg(snap.latency_ms)
					.arg(snap.count)
					.arg(live));
			break;
		case MTX_API_UNKNOWN:
			status_->setText(uiText("Feeds.Status.Looking"));
			break;
		case MTX_API_UNAUTHORIZED:
			status_->setText(uiText("Feeds.Status.Unauthorized"));
			break;
		case MTX_API_NOT_FOUND:
			status_->setText(uiText("Feeds.Status.NoApi"));
			break;
		default: {
			/* nothing answering on this computer is the usual state of a CTD OBS that uses no feed server: say
			 * so plainly rather than as an error */
			const QString host = profile_->currentData(kHostRole).toString();
			const bool local = host == "127.0.0.1" || host == "localhost" || host == "::1";
			status_->setText(
				uiText(local && !seenInit_ ? "Feeds.Status.NothingLocal" : "Feeds.Status.Unreachable"));
			break;
		}
		}
	}

	std::string rowName(int row) const
	{
		const QTableWidgetItem *item = row >= 0 ? table_->item(row, ColName) : nullptr;
		return item ? item->text().toStdString() : std::string();
	}

	/* --------------------------------------------------------- actions -- */

	static obs_source_t *currentScene() { return obs_frontend_get_current_scene(); /* a reference */ }

	/* H11: a CTD Live Source for the path on this profile, named after it, fitted to the canvas (or to one cell of a
	 * cols × rows grid) */
	void addToScene(const std::string &path, obs_source_t *sceneSource, int cols, int rows, int index)
	{
		obs_scene_t *scene = obs_scene_from_source(sceneSource);
		if (!scene) {
			obs_source_release(sceneSource);
			return;
		}
		/* the source already made for this path, or a new one */
		obs_source_t *source = nullptr;
		const auto in = inObs_.find(path);
		if (in != inObs_.end())
			source = obs_get_source_by_name(in->second.source.c_str());
		if (!source) {
			std::string name = path;
			for (int n = 2;; n++) {
				obs_source_t *existing = obs_get_source_by_name(name.c_str());
				if (!existing)
					break;
				obs_source_release(existing);
				name = path + " " + std::to_string(n);
			}
			obs_data_t *settings = obs_data_create();
			obs_data_set_string(settings, "server", profileId_.c_str());
			obs_data_set_string(settings, "path", path.c_str());
			source = obs_source_create("ctd_live_source", name.c_str(), settings, nullptr);
			obs_data_release(settings);
		}
		if (source) {
			struct obs_video_info ovi = {};
			obs_get_video_info(&ovi);
			obs_sceneitem_t *item = obs_scene_add(scene, source);
			if (item && ovi.base_width && ovi.base_height) {
				const float w = cols ? (float)ovi.base_width / (float)cols : (float)ovi.base_width;
				const float h = rows ? (float)ovi.base_height / (float)rows : (float)ovi.base_height;
				const vec2 pos = {cols ? w * (float)(index % cols) : 0.0f,
						  rows ? h * (float)(index / std::max(cols, 1)) : 0.0f};
				const vec2 bounds = {w, h};
				obs_sceneitem_set_alignment(item, OBS_ALIGN_LEFT | OBS_ALIGN_TOP);
				obs_sceneitem_set_pos(item, &pos);
				obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_SCALE_INNER);
				obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
				obs_sceneitem_set_bounds(item, &bounds);
			}
			blog(LOG_INFO, "[CTD] feeds: added '%s' to '%s'", obs_source_get_name(source),
			     obs_source_get_name(sceneSource));
			obs_source_release(source);
		}
		obs_source_release(sceneSource);
		lastSeq_ = 0; /* the "In OBS" column at the next tick */
	}

	/* H12 */
	void addAllLive()
	{
		const int side = grid_->currentData().toInt();
		obs_source_t *scene = currentScene();
		if (!scene)
			return;
		int index = 0;
		for (const std::string &path : live_) {
			if (side && index >= side * side)
				break; /* the grid is full */
			addToScene(path, obs_source_get_ref(scene), side, side, index++);
		}
		obs_source_release(scene);
	}

	void reconnect(const std::string &path)
	{
		const auto in = inObs_.find(path);
		if (in == inObs_.end())
			return;
		obs_source_t *source = obs_get_source_by_name(in->second.source.c_str());
		if (source) {
			calldata_t cd = {};
			proc_handler_call(obs_source_get_proc_handler(source), "reconnect", &cd);
			calldata_free(&cd);
			obs_source_release(source);
		}
	}

	void openProperties(const std::string &path)
	{
		const auto in = inObs_.find(path);
		if (in == inObs_.end())
			return;
		obs_source_t *source = obs_get_source_by_name(in->second.source.c_str());
		if (source) {
			obs_frontend_open_source_properties(source);
			obs_source_release(source);
		}
	}

	/* H11: the publish URLs MediaMTX accepts for this path, on its default ports */
	void copyPublishUrl(const std::string &path, const QString &kind)
	{
		struct ctd_server s;
		if (!servers_get(profileId_.c_str(), &s))
			return;
		const QString host = qs(s.host), name = QString::fromStdString(path);
		QString url;
		if (kind == "srt")
			url = QString("srt://%1:%2?streamid=publish:%3").arg(host).arg(s.srt_port).arg(name);
		else if (kind == "rtmp")
			url = QString("rtmp://%1:1935/%2").arg(host, name);
		else
			url = QString("http://%1:8889/%2/whip").arg(host, name);
		ctd_server_free(&s);
		QApplication::clipboard()->setText(url);
	}

	void rowMenu(const QPoint &pos)
	{
		const int row = table_->rowAt(pos.y());
		const std::string path = rowName(row);
		if (path.empty())
			return;
		const bool inObs = inObs_.count(path) > 0;
		QMenu menu(this);
		menu.addAction(uiText("Feeds.Menu.AddToCurrent"),
			       [this, path] { addToScene(path, currentScene(), 0, 0, 0); });
		QMenu *to = menu.addMenu(uiText("Feeds.Menu.AddToScene"));
		struct obs_frontend_source_list scenes = {};
		obs_frontend_get_scenes(&scenes);
		for (size_t i = 0; i < scenes.sources.num; i++) {
			obs_source_t *scene = scenes.sources.array[i];
			const QString name = qs(obs_source_get_name(scene));
			to->addAction(name, [this, path, name] {
				obs_source_t *target = obs_get_source_by_name(name.toUtf8().constData());
				if (target)
					addToScene(path, target, 0, 0, 0);
			});
		}
		obs_frontend_source_list_free(&scenes);
		QMenu *copy = menu.addMenu(uiText("Feeds.Menu.CopyUrl"));
		copy->addAction("SRT", [this, path] { copyPublishUrl(path, "srt"); });
		copy->addAction("RTMP", [this, path] { copyPublishUrl(path, "rtmp"); });
		copy->addAction("WHIP (WebRTC)", [this, path] { copyPublishUrl(path, "whip"); });
		/* H8: only when the profile allows changing the server */
		struct ctd_server s;
		const bool writes = servers_get(profileId_.c_str(), &s) && s.allow_writes;
		ctd_server_free(&s);
		if (writes) {
			menu.addSeparator();
			const auto pub = publishers_.find(path);
			menu.addAction(uiText("Feeds.Menu.Kick"), [this, path] {
				    kickPublisher(path);
			    })->setEnabled(pub != publishers_.end() && !pub->second.second.empty());
			menu.addAction(uiText("Feeds.Menu.RemovePath"), [this, path] { removePath(path); });
		}
		menu.addSeparator();
		menu.addAction(uiText("Feeds.Menu.Reconnect"), [this, path] { reconnect(path); })->setEnabled(inObs);
		menu.addAction(uiText("Feeds.Menu.Properties"), [this, path] {
			    openProperties(path);
		    })->setEnabled(inObs);
		menu.exec(table_->viewport()->mapToGlobal(pos));
	}

	/* ------------------------------------------------ F1 from CTD Relay -- */

	static constexpr uint64_t kRelayRebuild = UINT64_MAX; /* a seq no snapshot has: rebuild at the next tick */

	/* Once a second while the dock shows. The snapshot is a copy (no network); the list is rebuilt only when it
	 * changed, the "In CTD OBS" column every time (a source's state changes without the snapshot changing). */
	void refreshRelay()
	{
		if (!isVisible())
			return;
		struct ms_snapshot snap;
		ms_snapshot_get(&snap);
		if (snap.seq != relaySeq_) {
			relaySeq_ = snap.seq;
			showRelay(snap);
		}
		ms_snapshot_free(&snap);
		showRelayInObs();
	}

	static QString relayProfileName(const struct ms_snapshot &snap, const std::string &id)
	{
		for (size_t i = 0; snap.profiles && i < obs_data_array_count(snap.profiles); i++) {
			obs_data_t *item = obs_data_array_item(snap.profiles, i);
			const bool match = id == obs_data_get_string(item, "id");
			const QString name = qs(obs_data_get_string(item, "name"));
			obs_data_release(item);
			if (match)
				return name.isEmpty() ? QString::fromStdString(id) : name;
		}
		return QString::fromStdString(id);
	}

	/* the profiles this connection may watch. Selected: the one chosen here, else the one OBS sends to, else the
	 * first. */
	void fillRelayProfiles(const struct ms_snapshot &snap)
	{
		const std::string sends = snap.profile_id ? snap.profile_id : "";
		std::vector<std::pair<QString, QString>> wanted; /* name, id */
		int select = -1, sendsAt = -1;
		for (size_t i = 0; snap.profiles && i < obs_data_array_count(snap.profiles); i++) {
			obs_data_t *item = obs_data_array_item(snap.profiles, i);
			const std::string id = obs_data_get_string(item, "id");
			const QString name = qs(obs_data_get_string(item, "name"));
			obs_data_release(item);
			/* a token limited to one profile may watch only that one */
			if (!rf_safe_profile_id(id.c_str()) || (snap.profile_locked && id != sends))
				continue;
			wanted.emplace_back(name.isEmpty() ? QString::fromStdString(id) : name,
					    QString::fromStdString(id));
			if (id == relayPicked_)
				select = (int)wanted.size() - 1;
			if (id == sends)
				sendsAt = (int)wanted.size() - 1;
		}
		if (select < 0)
			select = sendsAt >= 0 ? sendsAt : (wanted.empty() ? -1 : 0);
		/* the same list: left alone, so an open drop-down stays open */
		bool same = (int)wanted.size() == relayProfile_->count();
		for (int i = 0; same && i < relayProfile_->count(); i++)
			same = relayProfile_->itemText(i) == wanted[i].first &&
			       relayProfile_->itemData(i).toString() == wanted[i].second;
		if (!same) {
			relayProfile_->clear();
			for (const auto &[name, id] : wanted)
				relayProfile_->addItem(name, id);
		}
		if (relayProfile_->currentIndex() != select)
			relayProfile_->setCurrentIndex(select);
	}

	/* Why asking failed. upgrade_message is "Couldn't ask CTD Relay: <why>", or for a Relay too old to add
	 * permissions a line that says to pair again, which isn't the way here: that one says to update CTD Relay. */
	static QString relayUpgradeFailed(const QString &message)
	{
		if (message == uiText("Relay.Upgrade.Unsupported"))
			return uiText("RelayFeed.Allow.Failed") + " " + uiText("RelayFeed.State.Unsupported");
		return message.isEmpty() ? uiText("RelayFeed.Allow.Failed") : message;
	}

	/* the line above the list: not connected, or why video may not play and what to do */
	void showRelayAccess(const struct ms_snapshot &snap)
	{
		relayNote_->setTextFormat(Qt::PlainText);
		relayAllow_->hide();
		if (snap.link != MS_CONNECTED) {
			relayNote_->setText(uiText("RelayFeed.State.NotConnected"));
			relayNote_->show();
			return;
		}
		if (ms_snapshot_has_scope(&snap, kRelayFeedScope)) {
			relayNote_->clear();
			relayNote_->hide();
			return;
		}
		relayNote_->show();
		const QString approve = qs(snap.upgrade_approve_url);
		if (snap.upgrade_state == MS_UPGRADE_PENDING && !approve.isEmpty()) {
			const QUrl url(approve);
			const QString shown = approve.toHtmlEscaped();
			const QString html = fillPercentS(uiText("RelayFeed.Allow.Pending"), {shown, shown});
			/* a link only to a web page: the address comes from the server */
			if (url.isValid() && (url.scheme() == "http" || url.scheme() == "https")) {
				relayNote_->setTextFormat(Qt::RichText);
				relayNote_->setText(html);
			} else {
				relayNote_->setText(QTextDocumentFragment::fromHtml(html).toPlainText());
			}
			return;
		}
		QString text = uiText("RelayFeed.State.NeedVideo");
		if (snap.upgrade_state == MS_UPGRADE_DENIED)
			text += " " + uiText("RelayFeed.Allow.Denied");
		else if (snap.upgrade_state == MS_UPGRADE_EXPIRED)
			text += " " + uiText("RelayFeed.Allow.Expired");
		else if (snap.upgrade_state == MS_UPGRADE_FAILED)
			text += " " + relayUpgradeFailed(qs(snap.upgrade_message));
		relayNote_->setText(text);
		relayAllow_->show();
		/* asking, or pending without an address yet: one request at a time */
		relayAllow_->setEnabled(snap.upgrade_state != MS_UPGRADE_ASKING &&
					snap.upgrade_state != MS_UPGRADE_PENDING);
	}

	/* a feed's "problem": { message, blocking } or null */
	static void readProblem(obs_data_t *item, RelayRow &row)
	{
		obs_data_t *problem = obs_data_get_obj(item, "problem");
		if (problem) {
			row.problem = qs(obs_data_get_string(problem, "message"));
			row.blocking = obs_data_get_bool(problem, "blocking");
		}
		obs_data_release(problem);
	}

	/* Landscape or Vertical; their state is known only for the profile this OBS sends to (its GET /status) */
	static RelayRow mainFeed(const struct ms_snapshot &snap, const std::string &profile, const QString &profileName,
				 const char *feed, const char *labelKey, const char *sourceKey)
	{
		RelayRow row;
		row.feed = feed;
		row.label = uiText(labelKey);
		/* "Main - Landscape", as the source's own properties name it */
		row.source = fillPercentS(uiText(sourceKey), {profileName});
		if (!snap.status || profile != (snap.profile_id ? snap.profile_id : ""))
			return row;
		obs_data_array_t *feeds = obs_data_get_array(snap.status, "feeds");
		for (size_t i = 0; feeds && i < obs_data_array_count(feeds); i++) {
			obs_data_t *item = obs_data_array_item(feeds, i);
			if (strcmp(obs_data_get_string(item, "feed"), feed) == 0) {
				row.known = true;
				row.online = obs_data_get_bool(item, "online");
				readProblem(item, row);
			}
			obs_data_release(item);
		}
		obs_data_array_release(feeds);
		return row;
	}

	/* one of guest_feeds[profile].guestFeeds; false for a slot that can't be a setting */
	static bool extraFeed(obs_data_t *item, RelayRow &row)
	{
		struct rf_feed feed = {RF_FEED_GUEST, ""};
		snprintf(feed.slot, sizeof(feed.slot), "%s", obs_data_get_string(item, "slot"));
		char setting[32];
		rf_feed_setting(&feed, setting, sizeof(setting));
		struct rf_feed check;
		if (!rf_parse_feed(setting, &check))
			return false;
		row.feed = setting;
		row.label = qs(obs_data_get_string(item, "name"));
		if (row.label.isEmpty())
			row.label = qs(feed.slot);
		row.source = row.label;
		row.known = true;
		row.online = obs_data_get_bool(item, "online");
		readProblem(item, row);
		/* bitrateWarning: true, or (should Relay send one) the warning itself */
		obs_data_item_t *warning = obs_data_item_byname(item, "bitrateWarning");
		if (warning) {
			if (obs_data_item_gettype(warning) == OBS_DATA_BOOLEAN && obs_data_item_get_bool(warning))
				row.warning = uiText("Feeds.Relay.BitrateWarning");
			else if (obs_data_item_gettype(warning) == OBS_DATA_STRING)
				row.warning = qs(obs_data_item_get_string(warning));
			obs_data_item_release(&warning);
		}
		obs_data_t *video = obs_data_get_obj(item, "video");
		if (video && obs_data_get_int(video, "width") > 0)
			row.detail = uiText("Feeds.Relay.Video")
					     .arg(qs(obs_data_get_string(video, "codec")))
					     .arg(obs_data_get_int(video, "width"))
					     .arg(obs_data_get_int(video, "height"));
		obs_data_release(video);
		return true;
	}

	void addRelayRow(QTreeWidgetItem *parent, const RelayRow &row, const std::string &profile)
	{
		auto *item = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(relayFeeds_);
		item->setText(RelayColFeed, row.label);
		item->setData(RelayColFeed, Qt::UserRole,
			      QString::fromStdString(relayKey(profile.c_str(), row.feed.c_str())));
		QStringList state;
		if (row.known)
			state << (row.online ? "● " + uiText("Feeds.Relay.Online")
					     : "○ " + uiText("Feeds.Relay.Offline"));
		if (!row.problem.isEmpty())
			state << row.problem;
		if (!row.warning.isEmpty())
			state << row.warning;
		item->setText(RelayColState, state.join(" · "));
		item->setToolTip(RelayColState,
				 state.join("\n") + (row.detail.isEmpty() ? QString() : "\n" + row.detail));
		if (!row.problem.isEmpty() && row.blocking)
			item->setForeground(RelayColState, ctd::tallyRed());
		else if (!row.problem.isEmpty() || !row.warning.isEmpty())
			item->setForeground(RelayColState, ctd::magenta());
		else if (!row.online)
			item->setForeground(RelayColState, ctd::inkMuted());

		auto *add = ctd::button(new QPushButton(uiText("Feeds.Relay.Add"), relayFeeds_));
		const std::string feed = row.feed;
		const QString label = row.source;
		/* after the click has returned: the list may be rebuilt (deleting this button) while a dialog is up */
		connect(add, &QPushButton::clicked, this, [this, profile, feed, label] {
			QMetaObject::invokeMethod(
				this, [this, profile, feed, label] { addRelayFeed(profile, feed, label); },
				Qt::QueuedConnection);
		});
		relayFeeds_->setItemWidget(item, RelayColAdd, add);
	}

	/* what a row shows, to rebuild the list only when that changed: seq goes up on any change (chat, bitrates) */
	static QString relaySignature(const RelayRow &row)
	{
		QStringList parts;
		parts << QString::fromStdString(row.feed) << row.label << row.source << QString::number(row.known)
		      << QString::number(row.online) << row.problem << QString::number(row.blocking) << row.warning
		      << row.detail;
		return parts.join(QChar(0x1f));
	}

	void showRelay(const struct ms_snapshot &snap)
	{
		showRelayAccess(snap);
		const bool connected = snap.link == MS_CONNECTED;
		if (connected)
			fillRelayProfiles(snap);
		const std::string profile = relayProfile_->currentData().toString().toStdString();
		relayProfile_->setVisible(connected && relayProfile_->count() > 0);
		relayFeeds_->setVisible(connected && !profile.empty());
		if (!connected || profile.empty()) {
			relayFeeds_->clear();
			relaySignature_.clear();
			if (connected)
				relayAction_->setText(uiText("Feeds.Relay.NoProfiles"));
			else
				relayAction_->clear();
			return;
		}
		if (relayAction_->text() == uiText("Feeds.Relay.NoProfiles"))
			relayAction_->clear();

		const QString profileName = relayProfile_->currentText();
		const RelayRow landscape = mainFeed(snap, profile, profileName, "landscape", "Feeds.Relay.Landscape",
						    "RelayFeed.Label.Landscape");
		const RelayRow vertical = mainFeed(snap, profile, profileName, "vertical", "Feeds.Relay.Vertical",
						   "RelayFeed.Label.Vertical");
		std::vector<RelayRow> extras;
		obs_data_t *list = snap.guest_feeds ? obs_data_get_obj(snap.guest_feeds, profile.c_str()) : nullptr;
		const bool listKnown = list != nullptr;
		obs_data_array_t *items = list ? obs_data_get_array(list, "guestFeeds") : nullptr;
		for (size_t i = 0; items && i < obs_data_array_count(items); i++) {
			obs_data_t *item = obs_data_array_item(items, i);
			RelayRow row;
			if (extraFeed(item, row))
				extras.push_back(row);
			obs_data_release(item);
		}
		obs_data_array_release(items);
		obs_data_release(list);

		QStringList signature{QString::fromStdString(profile), QString::number(listKnown),
				      relaySignature(landscape), relaySignature(vertical)};
		for (const RelayRow &row : extras)
			signature << relaySignature(row);
		const QString joined = signature.join(QChar(0x1e));
		if (joined == relaySignature_)
			return;
		relaySignature_ = joined;

		relayFeeds_->clear();
		addRelayRow(nullptr, landscape, profile);
		addRelayRow(nullptr, vertical, profile);
		/* named as in CTD Relay's own pages */
		auto *extra = new QTreeWidgetItem(relayFeeds_);
		extra->setText(RelayColFeed, uiText("Feeds.Relay.Extra"));
		extra->setFirstColumnSpanned(true);
		extra->setFlags(Qt::ItemIsEnabled);
		QFont bold = extra->font(RelayColFeed);
		bold.setBold(true);
		extra->setFont(RelayColFeed, bold);
		for (const RelayRow &row : extras)
			addRelayRow(extra, row, profile);
		if (extras.empty()) {
			auto *none = new QTreeWidgetItem(extra);
			none->setText(RelayColFeed,
				      uiText(listKnown ? "Feeds.Relay.Extra.None" : "Feeds.Relay.Extra.Unknown"));
			none->setFirstColumnSpanned(true);
			none->setFlags(Qt::ItemIsEnabled);
			none->setForeground(RelayColFeed, ctd::inkMuted());
		}
		extra->setExpanded(true);
	}

	/* the CTD Relay Feed sources in OBS, by relayKey; the first of each, with what it is doing */
	static std::map<std::string, RelayInObs> findRelayInObs()
	{
		std::vector<obs_source_t *> found;
		obs_enum_sources(
			[](void *param, obs_source_t *source) {
				const char *id = obs_source_get_unversioned_id(source);
				if (id && strcmp(id, kRelayFeedSource) == 0 && !obs_source_removed(source)) {
					obs_source_t *ref = obs_source_get_ref(source);
					if (ref)
						static_cast<std::vector<obs_source_t *> *>(param)->push_back(ref);
				}
				return true;
			},
			&found);
		std::map<std::string, RelayInObs> byFeed;
		for (obs_source_t *source : found) {
			obs_data_t *settings = obs_source_get_settings(source);
			const std::string key = relayKey(obs_data_get_string(settings, "profile"),
							 obs_data_get_string(settings, "feed"));
			obs_data_release(settings);
			if (!key.empty() && !byFeed.count(key)) {
				RelayInObs in;
				in.source = obs_source_get_name(source);
				calldata_t cd = {};
				if (proc_handler_call(obs_source_get_proc_handler(source), "ctd_relay_feed_state",
						      &cd)) {
					const char *state = nullptr, *text = nullptr;
					calldata_get_string(&cd, "state", &state);
					calldata_get_string(&cd, "text", &text);
					in.state = state ? state : "";
					in.text = qs(text);
				}
				calldata_free(&cd);
				byFeed[key] = in;
			}
			obs_source_release(source);
		}
		return byFeed;
	}

	static void relayInObsCell(QTreeWidgetItem *item, const std::map<std::string, RelayInObs> &inObs)
	{
		const std::string key = item->data(RelayColFeed, Qt::UserRole).toString().toStdString();
		const auto in = key.empty() ? inObs.end() : inObs.find(key);
		if (in == inObs.end()) {
			item->setText(RelayColInObs, QString());
			item->setToolTip(RelayColInObs, QString());
			return;
		}
		const std::string &state = in->second.state;
		const bool fine = state == "live" || state == "hidden" || state == "connecting" ||
				  state == "reconnecting";
		const char *textKey = state == "live"     ? "Feeds.Relay.InObs.Live"
				      : state == "hidden" ? "Feeds.Relay.InObs.Hidden"
				      : fine              ? "Feeds.Relay.InObs.Connecting"
							  : "Feeds.Relay.InObs.Problem";
		item->setText(RelayColInObs, uiText(textKey).arg(QString::fromStdString(in->second.source)));
		item->setToolTip(RelayColInObs, in->second.text);
		item->setForeground(RelayColInObs, fine ? ctd::inkBody() : ctd::magenta());
	}

	void showRelayInObs()
	{
		if (!relayFeeds_->isVisible())
			return;
		const std::map<std::string, RelayInObs> inObs = findRelayInObs();
		for (int i = 0; i < relayFeeds_->topLevelItemCount(); i++) {
			QTreeWidgetItem *top = relayFeeds_->topLevelItem(i);
			relayInObsCell(top, inObs);
			for (int c = 0; c < top->childCount(); c++)
				relayInObsCell(top->child(c), inObs);
		}
	}

	/* "Add as source": the CTD Relay Feed source OBS already has for this feed, else a new one, in the current
	 * scene. Relay counts every source as a player (two at most on an extra feed), so never a second source. */
	void addRelayFeed(const std::string &profile, const std::string &feed, const QString &label)
	{
		struct rf_feed parsed;
		if (!rf_safe_profile_id(profile.c_str()) || !rf_parse_feed(feed.c_str(), &parsed))
			return;
		/* this OBS's own Landscape feed in its main (landscape) canvas: the program inside itself */
		struct ms_snapshot snap;
		ms_snapshot_get(&snap);
		const bool loop =
			rf_is_feedback(profile.c_str(), &parsed, snap.profile_id ? snap.profile_id : "", "landscape");
		const QString profileName = relayProfileName(snap, profile);
		ms_snapshot_free(&snap);
		if (loop) {
			QMessageBox box(QMessageBox::Warning, uiText("Common.DialogTitle"),
					fillPercentS(uiText("RelayFeed.Loop.Landscape"), {profileName}),
					QMessageBox::Cancel, this);
			QPushButton *anyway = box.addButton(uiText("Feeds.Relay.AddAnyway"), QMessageBox::AcceptRole);
			box.setDefaultButton(QMessageBox::Cancel);
			box.setEscapeButton(QMessageBox::Cancel);
			box.exec();
			if (box.clickedButton() != anyway)
				return;
		}

		obs_source_t *sceneSource = currentScene(); /* after the question: the scene may have changed */
		obs_scene_t *scene = obs_scene_from_source(sceneSource);
		if (!scene) {
			obs_source_release(sceneSource);
			relayAction_->setText(uiText("Feeds.Relay.NoScene"));
			return;
		}
		obs_source_t *source = nullptr;
		const std::map<std::string, RelayInObs> inObs = findRelayInObs();
		const auto in = inObs.find(relayKey(profile.c_str(), feed.c_str()));
		if (in != inObs.end())
			source = obs_get_source_by_name(in->second.source.c_str());
		if (source && obs_scene_find_source(scene, obs_source_get_name(source))) {
			relayAction_->setText(
				uiText("Feeds.Relay.AlreadyInScene")
					.arg(qs(obs_source_get_name(source)), qs(obs_source_get_name(sceneSource))));
			obs_source_release(source);
			obs_source_release(sceneSource);
			return;
		}
		if (!source) {
			const std::string base = uiText("Feeds.Relay.SourceName").arg(label).toStdString();
			std::string name = base;
			for (int n = 2;; n++) {
				obs_source_t *existing = obs_get_source_by_name(name.c_str());
				if (!existing)
					break;
				obs_source_release(existing);
				name = base + " " + std::to_string(n);
			}
			/* nothing secret: the source uses CTD OBS's own connection to CTD Relay */
			obs_data_t *settings = obs_data_create();
			obs_data_set_string(settings, "profile", profile.c_str());
			obs_data_set_string(settings, "feed", feed.c_str());
			obs_data_set_string(settings, "feed_label", label.toUtf8().constData());
			source = obs_source_create(kRelayFeedSource, name.c_str(), settings, nullptr);
			obs_data_release(settings);
		}
		if (source) {
			struct obs_video_info ovi = {};
			obs_get_video_info(&ovi);
			obs_sceneitem_t *item = obs_scene_add(scene, source);
			if (item && ovi.base_width && ovi.base_height) {
				const vec2 pos = {0.0f, 0.0f};
				const vec2 bounds = {(float)ovi.base_width, (float)ovi.base_height};
				obs_sceneitem_set_alignment(item, OBS_ALIGN_LEFT | OBS_ALIGN_TOP);
				obs_sceneitem_set_pos(item, &pos);
				obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_SCALE_INNER);
				obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
				obs_sceneitem_set_bounds(item, &bounds);
			}
			blog(LOG_INFO, "[CTD] feeds: added CTD Relay Feed '%s' to '%s'", obs_source_get_name(source),
			     obs_source_get_name(sceneSource));
			relayAction_->setText(
				uiText("Feeds.Relay.Added")
					.arg(qs(obs_source_get_name(source)), qs(obs_source_get_name(sceneSource))));
			obs_source_release(source);
		} else {
			relayAction_->setText(uiText("Feeds.Relay.CreateFailed"));
		}
		obs_source_release(sceneSource);
		showRelayInObs();
	}

	QComboBox *profile_;
	QLabel *status_;
	QPushButton *addAll_;
	QComboBox *grid_;
	QTableWidget *table_;
	std::string profileId_;
	struct mtx_poller *poller_ = nullptr;
	uint64_t lastSeq_ = 0;
	uint64_t lastIssueSeq_ = 0;
	QListWidget *issues_;
	QLabel *syncLabel_;
	QTreeWidget *sync_;
	/* F6 */
	QWidget *syncControls_;
	QCheckBox *autoSync_;
	QPushButton *syncAll_;
	QPushButton *addLocal_;
	QPushButton *removeLocal_;
	QPushButton *nudgeMinus_;
	QPushButton *nudgePlus_;
	QLabel *nudgeLabel_;
	QLabel *timingLabel_;
	QTreeWidget *timing_;
	QLabel *timingNote_;
	std::vector<struct ctd_sync_group_view> syncGroups_;
	std::map<std::string, std::deque<double>> history_;
	std::map<std::string, InObs> inObs_;
	std::vector<std::string> live_;
	std::map<std::string, std::pair<std::string, std::string>> publishers_; /* path → publisher type, id */
	QCheckBox *autoAdd_;
	QComboBox *autoScene_;
	QPushButton *createPath_;
	QLabel *action_;
	uint64_t autoSeq_ = 0;
	std::set<std::string> seenLive_;
	bool seenInit_ = false;
	QLabel *relayNote_;
	QComboBox *relayProfile_;
	QPushButton *relayAllow_;
	QTreeWidget *relayFeeds_;
	QLabel *relayAction_;
	std::string relayPicked_; /* the CTD Relay profile chosen here, or empty: the one this OBS sends to */
	uint64_t relaySeq_ = kRelayRebuild;
	QString relaySignature_; /* what the list shows now (relaySignature) */
};

} // namespace

static QPointer<FeedsDock> feedsDock;

/* Brings the dock into view (the CTD Relay dock's "Incoming feeds…"). UI thread only. */
extern "C" void ctd_feeds_dock_show(void)
{
	if (!feedsDock)
		return;
	for (QWidget *w = feedsDock->parentWidget(); w; w = w->parentWidget()) {
		if (auto *dock = qobject_cast<QDockWidget *>(w)) {
			dock->setVisible(true);
			dock->raise();
			break;
		}
	}
}

/* Module unload, first: the docks' and dialogs' network workers (ui-workers.hpp) stop and are waited for, before the
 * issues, the servers and libcurl they use go. A MediaMTX call polls the interrupt; the rest end within their
 * timeouts. */
extern "C" void ctd_ui_workers_shutdown(void)
{
	ctd::workers::Pool &p = ctd::workers::pool();
	p.stopping = true;
	std::unique_lock<std::mutex> lock(p.mutex);
	if (!p.idle.wait_for(lock, std::chrono::seconds(15), [&p] { return p.running == 0; }))
		blog(LOG_WARNING, "[CTD] %d network call(s) of the docks didn't stop in time", p.running);
}

extern "C" void ctd_feeds_dock_register(void)
{
	auto *main = static_cast<QWidget *>(obs_frontend_get_main_window());
	auto *dock = new FeedsDock(main);
	/* the id from when this was the "CTD Hub" dock: saved layouts (and CTD OBS's CTD menu) find it by this */
	if (!obs_frontend_add_dock_by_id("ctd-hub", obs_module_text("Feeds.Title"), dock)) {
		delete dock;
		return;
	}
	feedsDock = dock;
}
