/*
 * Nextcloud uploads (CTD OBS F9): the UI. See docs/nextcloud.md.
 *
 * - The "Nextcloud" group in Settings ▸ CTD (ctd_nextcloud_section_create, made by the CTD section in
 *   settings-section.cpp): sign in through the browser, the folder, the options, and how the uploads are doing.
 * - A controller that lives as long as CTD OBS: it opens the browser for a sign-in (also when Settings was closed in
 *   the meantime) and offers to delete local copies once Nextcloud's copies were checked twice. The offer never
 *   appears while CTD OBS streams or records, never takes focus from a show, and a "yes" moves files to the Trash
 *   (Recycle Bin), never deletes them for good.
 *
 * UI thread only. The worker (src/nextcloud/nextcloud.c) tells us about changes from its own thread; they are posted
 * here and coalesced.
 */

#include <obs-frontend-api.h>
#include <obs-module.h>

#include <QAbstractButton>
#include <QCheckBox>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QUrl>
#include <QVector>
#include <QVBoxLayout>

#include <atomic>
#include <vector>

#include "../nextcloud/nextcloud.h"

namespace {

QString text(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

bool outputStreamingCb(void *param, obs_output_t *output)
{
	auto *live = static_cast<bool *>(param);
	if ((obs_output_get_flags(output) & OBS_OUTPUT_SERVICE) && obs_output_active(output)) {
		*live = true;
		return false;
	}
	return true;
}

/* A show is on: streaming (any output, the vertical canvas's too) or recording. The offer waits. */
bool showRunning()
{
	if (obs_frontend_streaming_active() || obs_frontend_recording_active())
		return true;
	bool live = false;
	obs_enum_outputs(outputStreamingCb, &live);
	return live;
}

class NextcloudController;
class NextcloudSection;
NextcloudController *controller = nullptr;
void refreshSection(NextcloudSection *section);
std::atomic<bool> postPending{false};

class OfferDialog : public QDialog {
public:
	explicit OfferDialog(QWidget *parent) : QDialog(parent)
	{
		setWindowTitle(text("Nextcloud.Offer.Title"));
		setAttribute(Qt::WA_DeleteOnClose);
		setModal(false);
		auto *layout = new QVBoxLayout(this);
		auto *intro = new QLabel(text("Nextcloud.Offer.Text"), this);
		intro->setWordWrap(true);
		layout->addWidget(intro);
		list_ = new QListWidget(this);
		layout->addWidget(list_, 1);
		auto *buttons = new QDialogButtonBox(this);
		trash_ = buttons->addButton(text("Nextcloud.Offer.Trash"), QDialogButtonBox::AcceptRole);
		keep_ = buttons->addButton(text("Nextcloud.Offer.Keep"), QDialogButtonBox::DestructiveRole);
		later_ = buttons->addButton(text("Nextcloud.Offer.Later"), QDialogButtonBox::RejectRole);
		/* nothing happens on Return by accident */
		for (QAbstractButton *b : buttons->buttons())
			if (auto *pb = qobject_cast<QPushButton *>(b)) {
				pb->setAutoDefault(false);
				pb->setDefault(false);
			}
		layout->addWidget(buttons);
		connect(trash_, &QPushButton::clicked, this, [this] { answer(true); });
		connect(keep_, &QPushButton::clicked, this, [this] { answer(false); });
		connect(later_, &QPushButton::clicked, this, [this] { close(); });
		resize(560, 320);
		reload();
	}

	/*
	 * The list as the worker has it now. Rebuilt only when the set of files changed; ticks are kept. The files
	 * listed when the dialog opens are ticked; files that arrive while it is open are added unticked, so nothing
	 * the person hasn't looked at goes because they pressed Move to Trash.
	 */
	void reload()
	{
		if (busy_)
			return;
		struct nextcloud_offer *offers = nullptr;
		const size_t n = nextcloud_offers_get(&offers);
		QStringList ids;
		for (size_t i = 0; i < n; i++)
			ids << QString::fromUtf8(offers[i].id);
		if (ids != shown_) {
			QStringList ticked;
			for (int i = 0; i < list_->count(); i++)
				if (list_->item(i)->checkState() == Qt::Checked)
					ticked << list_->item(i)->data(Qt::UserRole).toString();
			const bool first = shown_.isEmpty() && list_->count() == 0;
			list_->clear();
			for (size_t i = 0; i < n; i++) {
				const QString id = QString::fromUtf8(offers[i].id);
				const QString path = QString::fromUtf8(offers[i].path);
				const QString name = path.section('/', -1).section('\\', -1);
				auto *item = new QListWidgetItem(
					text("Nextcloud.Offer.Item")
						.arg(name, QLocale().formattedDataSize(offers[i].size),
						     QString::fromUtf8(offers[i].target)),
					list_);
				item->setData(Qt::UserRole, id);
				item->setData(Qt::UserRole + 1, path);
				item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
				item->setCheckState(first || ticked.contains(id) ? Qt::Checked : Qt::Unchecked);
			}
			shown_ = ids;
		}
		nextcloud_offers_free(offers, n);
		trash_->setEnabled(n > 0);
		keep_->setEnabled(n > 0);
		if (n == 0)
			close();
	}

private:
	/* trash: the ticked files go to the Trash, the others are kept */
	void answer(bool trash)
	{
		/* everything this needs, copied out first: answering notifies, and nothing below may touch the list */
		struct Choice {
			QByteArray id;
			QString path;
			bool ticked;
		};
		QVector<Choice> choices;
		for (int i = 0; i < list_->count(); i++) {
			const QListWidgetItem *item = list_->item(i);
			choices.push_back({item->data(Qt::UserRole).toString().toUtf8(),
					   item->data(Qt::UserRole + 1).toString(), item->checkState() == Qt::Checked});
		}
		busy_ = true;
		hide();
		QPointer<OfferDialog> self(this);
		QStringList problems;
		for (const Choice &c : choices) {
			const QString name = c.path.section('/', -1).section('\\', -1);
			if (!trash || !c.ticked) {
				nextcloud_offer_answered(c.id.constData(), false);
				continue;
			}
			/* only the exact file that was checked, unchanged since */
			if (!nextcloud_offer_still_valid(c.id.constData())) {
				problems << text("Nextcloud.Offer.Changed").arg(name);
				nextcloud_offer_answered(c.id.constData(), false);
				continue;
			}
			const bool moved = QFile::moveToTrash(c.path);
			if (!moved)
				problems << text("Nextcloud.Offer.TrashFailed").arg(name);
			nextcloud_offer_answered(c.id.constData(), moved);
		}
		QWidget *parent = parentWidget();
		if (self)
			self->deleteLater();
		if (!problems.isEmpty())
			QMessageBox::information(parent, text("Nextcloud.Offer.Title"), problems.join("\n"));
	}

	bool busy_ = false;
	QStringList shown_;
	QListWidget *list_;
	QPushButton *trash_, *keep_, *later_;
};

class NextcloudController : public QObject {
public:
	NextcloudController() : QObject(qApp) {}

	/* the Settings ▸ CTD groups that are open (usually none or one) */
	void addSection(NextcloudSection *section) { sections_.push_back(section); }
	void removeSection(NextcloudSection *section)
	{
		for (auto it = sections_.begin(); it != sections_.end(); ++it)
			if (*it == section) {
				sections_.erase(it);
				return;
			}
	}

	/* from the worker, via the event loop */
	void changed()
	{
		struct nextcloud_status s;
		nextcloud_status_get(&s);
		if (s.login == NEXTCLOUD_WAITING && s.login_url[0] && openedUrl_ != s.login_url) {
			openedUrl_ = QString::fromUtf8(s.login_url);
			QDesktopServices::openUrl(QUrl(openedUrl_));
		}
		if (s.login != NEXTCLOUD_WAITING)
			openedUrl_.clear();
		if (s.offers > snoozedAt_)
			snoozedAt_ = -1; /* something new: ask again */
		if (s.offers == 0)
			snoozedAt_ = -1;
		if (s.offers_seq != offersSeq_ || !dialog_) {
			offersSeq_ = s.offers_seq;
			maybeOffer(s.offers); /* not on every progress tick */
		}
		const std::vector<NextcloudSection *> open = sections_;
		for (NextcloudSection *section : open)
			refreshSection(section);
	}

	void reopenSignIn()
	{
		if (!openedUrl_.isEmpty())
			QDesktopServices::openUrl(QUrl(openedUrl_));
	}

	/* "Review…" in Settings: show the offer now, even if it was put off */
	void showOffers()
	{
		snoozedAt_ = -1;
		struct nextcloud_status s;
		nextcloud_status_get(&s);
		maybeOffer(s.offers, true);
	}

	void showEnded()
	{
		struct nextcloud_status s;
		nextcloud_status_get(&s);
		maybeOffer(s.offers);
	}

private:
	void maybeOffer(int offers, bool asked = false)
	{
		if (dialog_) {
			dialog_->reload();
			return;
		}
		if (offers <= 0 || (snoozedAt_ >= 0 && !asked) || (showRunning() && !asked))
			return;
		auto *main = static_cast<QWidget *>(obs_frontend_get_main_window());
		if (!main)
			return;
		dialog_ = new OfferDialog(main);
		connect(dialog_, &QObject::destroyed, this, [this, offers] {
			struct nextcloud_status s;
			nextcloud_status_get(&s);
			snoozedAt_ = s.offers > 0 ? s.offers : -1; /* "later": until there is a new one */
			(void)offers;
		});
		dialog_->setAttribute(Qt::WA_ShowWithoutActivating, !asked); /* never steals focus by itself */
		dialog_->show();
	}

	QString openedUrl_;
	QPointer<OfferDialog> dialog_;
	int snoozedAt_ = -1;
	uint64_t offersSeq_ = UINT64_MAX;
	std::vector<NextcloudSection *> sections_;
};

void notifyFromWorker(void *)
{
	/* any thread: one queued refresh at a time */
	if (postPending.exchange(true))
		return;
	QMetaObject::invokeMethod(
		qApp,
		[] {
			postPending = false;
			if (controller)
				controller->changed();
		},
		Qt::QueuedConnection);
}

void frontendEvent(enum obs_frontend_event event, void *)
{
	switch (event) {
	case OBS_FRONTEND_EVENT_STREAMING_STOPPED:
	case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
		if (controller)
			QMetaObject::invokeMethod(controller, [] { controller->showEnded(); }, Qt::QueuedConnection);
		break;
	case OBS_FRONTEND_EVENT_EXIT:
		nextcloud_set_notify(nullptr, nullptr);
		delete controller;
		controller = nullptr;
		break;
	default:
		break;
	}
}

/* ---- the Settings ▸ CTD group -------------------------------------------------------------------------------- */

class NextcloudSection : public QGroupBox {
public:
	explicit NextcloudSection(QWidget *parent) : QGroupBox(text("Nextcloud.Title"), parent)
	{
		auto *form = new QFormLayout(this);
		form->setRowWrapPolicy(QFormLayout::WrapLongRows);
		auto *intro = new QLabel(text("Nextcloud.Text"), this);
		intro->setWordWrap(true);
		form->addRow(intro);

		server_ = new QLineEdit(this);
		server_->setPlaceholderText(text("Nextcloud.Address.Placeholder"));
		signIn_ = new QPushButton(this);
		auto *row = new QHBoxLayout();
		row->addWidget(server_, 1);
		row->addWidget(signIn_);
		form->addRow(text("Nextcloud.Address"), row);
		status_ = new QLabel(this);
		status_->setWordWrap(true);
		form->addRow(text("Nextcloud.Status"), status_);
		openAgain_ = new QPushButton(text("Nextcloud.OpenAgain"), this);
		form->addRow(QString(), openAgain_);

		folder_ = new QLineEdit(this);
		form->addRow(text("Nextcloud.Folder"), folder_);
		folderHint_ = new QLabel(this);
		folderHint_->setWordWrap(true);
		form->addRow(QString(), folderHint_);

		recordings_ = new QCheckBox(text("Nextcloud.Recordings"), this);
		replays_ = new QCheckBox(text("Nextcloud.Replays"), this);
		pauseLive_ = new QCheckBox(text("Nextcloud.PauseLive"), this);
		pauseLive_->setToolTip(text("Nextcloud.PauseLiveTip"));
		askDelete_ = new QCheckBox(text("Nextcloud.AskDelete"), this);
		askDelete_->setToolTip(text("Nextcloud.AskDeleteTip"));
		form->addRow(QString(), recordings_);
		form->addRow(QString(), replays_);
		form->addRow(QString(), pauseLive_);
		form->addRow(QString(), askDelete_);

		queue_ = new QLabel(this);
		queue_->setWordWrap(true);
		retry_ = new QPushButton(text("Nextcloud.Retry"), this);
		review_ = new QPushButton(text("Nextcloud.ShowOffers"), this);
		auto *qrow = new QHBoxLayout();
		qrow->addWidget(queue_, 1);
		qrow->addWidget(review_);
		qrow->addWidget(retry_);
		form->addRow(text("Nextcloud.Queue"), qrow);

		connect(signIn_, &QPushButton::clicked, this, [this] { signInClicked(); });
		connect(server_, &QLineEdit::returnPressed, this, [this] {
			if (!server_->isReadOnly())
				signInClicked();
		});
		connect(openAgain_, &QPushButton::clicked, this, [] {
			if (controller)
				controller->reopenSignIn();
		});
		connect(folder_, &QLineEdit::editingFinished, this,
			[this] { nextcloud_set_folder(folder_->text().toUtf8().constData()); });
		for (QCheckBox *box : {recordings_, replays_, pauseLive_, askDelete_})
			connect(box, &QCheckBox::clicked, this, [this] {
				nextcloud_set_options(recordings_->isChecked(), replays_->isChecked(),
						      pauseLive_->isChecked(), askDelete_->isChecked());
			});
		connect(retry_, &QPushButton::clicked, this, [] { nextcloud_retry(); });
		connect(review_, &QPushButton::clicked, this, [] {
			if (controller)
				controller->showOffers();
		});
		if (controller)
			controller->addSection(this);
		refresh(true);
	}

	~NextcloudSection() override
	{
		if (controller)
			controller->removeSection(this);
	}

	void refresh(bool force = false)
	{
		struct nextcloud_status s;
		nextcloud_status_get(&s);
		if (!force && s.seq == lastSeq_)
			return;
		lastSeq_ = s.seq;
		showStatus(s);
	}

private:
	void signInClicked()
	{
		struct nextcloud_status s;
		nextcloud_status_get(&s);
		switch (s.login) {
		case NEXTCLOUD_SIGNED_IN:
			if (QMessageBox::question(this, text("Nextcloud.Title"), text("Nextcloud.SignOutQuestion")) ==
			    QMessageBox::Yes)
				nextcloud_sign_out();
			break;
		case NEXTCLOUD_STARTING:
		case NEXTCLOUD_WAITING:
			nextcloud_cancel_sign_in();
			break;
		default: {
			char message[300];
			if (!nextcloud_sign_in(server_->text().toUtf8().constData(), message, sizeof(message))) {
				localMessage_ = QString::fromUtf8(message);
				refresh(true);
				server_->setFocus();
			} else {
				localMessage_.clear();
			}
			break;
		}
		}
	}

	void showStatus(const struct nextcloud_status &s)
	{
		const QString server = QString::fromUtf8(s.server);
		const bool busy = s.login == NEXTCLOUD_STARTING || s.login == NEXTCLOUD_WAITING;
		const bool in = s.login == NEXTCLOUD_SIGNED_IN;

		if (!server_->hasFocus() && (in || busy || server_->text().isEmpty()))
			server_->setText(server);
		server_->setReadOnly(in || busy);
		signIn_->setText(text(in ? "Nextcloud.SignOut" : busy ? "Nextcloud.Cancel" : "Nextcloud.SignIn"));
		openAgain_->setVisible(s.login == NEXTCLOUD_WAITING);

		QString st;
		switch (s.login) {
		case NEXTCLOUD_SIGNED_IN:
			st = text("Nextcloud.Status.SignedIn").arg(QString::fromUtf8(s.account), server);
			break;
		case NEXTCLOUD_STARTING:
			st = text("Nextcloud.Status.Starting").arg(server);
			break;
		case NEXTCLOUD_WAITING:
			st = text("Nextcloud.Status.Waiting");
			break;
		case NEXTCLOUD_REFUSED:
			st = text("Nextcloud.Status.Refused").arg(server);
			break;
		default:
			st = text("Nextcloud.Status.SignedOut");
			break;
		}
		if (!localMessage_.isEmpty() && !in && !busy)
			st += "\n" + localMessage_;
		else if (s.message[0])
			st += "\n" + QString::fromUtf8(s.message);
		status_->setText(st);

		if (!folder_->hasFocus())
			folder_->setText(QString::fromUtf8(s.folder));
		folderHint_->setText(text("Nextcloud.FolderHint")
					     .arg(s.folder[0] ? QString::fromUtf8(s.folder) : text("Nextcloud.Root")));
		recordings_->setChecked(s.recordings);
		replays_->setChecked(s.replays);
		pauseLive_->setChecked(s.pause_live);
		askDelete_->setChecked(s.ask_delete);
		for (QWidget *w : {static_cast<QWidget *>(folder_), static_cast<QWidget *>(recordings_),
				   static_cast<QWidget *>(replays_), static_cast<QWidget *>(pauseLive_),
				   static_cast<QWidget *>(askDelete_)})
			w->setEnabled(true); /* options can be set before signing in */

		QStringList q;
		const QString name = QString::fromUtf8(s.active_name);
		if (s.active_step == 1)
			q << text("Nextcloud.Queue.Hashing").arg(name).arg(s.active_percent);
		else if (s.active_step == 2)
			q << text("Nextcloud.Queue.Uploading").arg(name).arg(s.active_percent);
		else if (s.active_step == 3)
			q << text("Nextcloud.Queue.Checking").arg(name).arg(s.active_percent);
		if (s.paused_live)
			q << text("Nextcloud.Queue.Paused");
		if (s.waiting > 0)
			q << text("Nextcloud.Queue.Waiting").arg(s.waiting);
		if (s.offers > 0)
			q << text("Nextcloud.Queue.Offers").arg(s.offers);
		if (s.retrying > 0)
			q << text("Nextcloud.Queue.Retrying").arg(s.retrying).arg(QString::fromUtf8(s.retry_message));
		if (s.failed > 0)
			q << text("Nextcloud.Queue.Failed").arg(s.failed).arg(QString::fromUtf8(s.failed_message));
		if (q.isEmpty())
			q << text("Nextcloud.Queue.Idle");
		queue_->setText(q.join("\n"));
		retry_->setVisible(s.failed > 0 || s.retrying > 0);
		review_->setVisible(s.offers > 0);
	}

	QLineEdit *server_, *folder_;
	QPushButton *signIn_, *openAgain_, *retry_, *review_;
	QLabel *status_, *folderHint_, *queue_;
	QCheckBox *recordings_, *replays_, *pauseLive_, *askDelete_;
	QString localMessage_;
	uint64_t lastSeq_ = UINT64_MAX;
};

void refreshSection(NextcloudSection *section)
{
	section->refresh();
}

} // namespace

QWidget *ctd_nextcloud_section_create(QWidget *parent)
{
	return new NextcloudSection(parent);
}

extern "C" void ctd_nextcloud_ui_register(void)
{
	controller = new NextcloudController();
	nextcloud_set_notify(notifyFromWorker, nullptr);
	obs_frontend_add_event_callback(frontendEvent, nullptr);
	/* files checked in an earlier session may still wait for an answer: ask once OBS is up */
	QMetaObject::invokeMethod(
		qApp,
		[] {
			if (controller)
				controller->changed();
		},
		Qt::QueuedConnection);
}

extern "C" void ctd_nextcloud_ui_shutdown(void)
{
	obs_frontend_remove_event_callback(frontendEvent, nullptr);
	nextcloud_set_notify(nullptr, nullptr);
	delete controller;
	controller = nullptr;
}
