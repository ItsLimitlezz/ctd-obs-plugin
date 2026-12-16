/*
 * The CTD Relay dock (SPEC section 5.5): connect by pairing, pick this OBS's profile, see its destinations,
 * alerts and chat live, send OBS's stream to the profile, pull its overlays in as browser sources on the right canvas,
 * ask CTD Overlay for new ones, and read the hub's shared timecode.
 *
 * All network work happens on the client's threads (multistream.c); this widget only reads its snapshot twice a second
 * and does the OBS-side changes, on the UI thread where the frontend API wants them.
 */

#include <obs-frontend-api.h>
#include <util/config-file.h>
#include <obs-module.h>
#include <util/platform.h>

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QColor>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QDockWidget>
#include <QFontDatabase>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QStringList>
#include <QTextBrowser>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QVBoxLayout>

#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

#include "../multistream.h"
#include "../uplink/uplink.h"
#include "../obs/servers.h"
#include "../obs/supervised.h"
#include "../overlay-scenes.h"
#include "../relay-encoder.h"
#include "../show/show.h"
#include "icons.hpp"
#include "overlay-sources.hpp"
#include "show-section.hpp"

namespace {

/* user-visible text, from data/locale */
QString uiText(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

/* the private settings keys that mark a browser source as one of the hub's overlays (H21): overlay-sources.hpp */
namespace ov = ctd::overlays;
constexpr const char *kOverlaySlot = ov::kSlot;
constexpr const char *kOverlayCanvas = ov::kCanvas;
constexpr const char *kOverlayName = ov::kName;
constexpr const char *kOverlayScene = ov::kScene;

QString str(obs_data_t *data, const char *key)
{
	return QString::fromUtf8(data ? obs_data_get_string(data, key) : "");
}

/* landscape or vertical: meta.canvas, else the shape */
QString overlayCanvas(obs_data_t *overlay)
{
	return ov::canvas(overlay);
}

QString overlaySlot(obs_data_t *overlay)
{
	return ov::slot(overlay);
}

/* One of the scenes CTD Overlay says a URL may pin (meta.scenes: [{ id, name, core? }]), for a source per scene. */
using OverlayScene = ov::Scene;

/* meta.scenes, the ones with an id; empty when the overlay offers no choice (one scene, or an older CTD Overlay) */
std::vector<OverlayScene> overlayScenes(obs_data_t *overlay)
{
	return ov::scenes(overlay);
}

/* stream keys are secrets: only their start is ever shown */
QString maskKey(const QString &key)
{
	return key.size() <= 6 ? QString("••••••") : key.left(6) + "••••••";
}

/* a host only reachable on its own network: loopback, RFC 1918, link-local, CGNAT, *.local, bare names */
bool isLanHost(const QString &host)
{
	const QString h = host.trimmed().toLower();
	if (h.isEmpty() || h == "localhost" || h.endsWith(".local") || h.endsWith(".lan") || h.endsWith(".home.arpa"))
		return true;
	const QStringList parts = h.split('.');
	if (parts.size() == 4) {
		int o[4];
		for (int i = 0; i < 4; i++) {
			bool ok = false;
			o[i] = parts[i].toInt(&ok);
			if (!ok || o[i] < 0 || o[i] > 255)
				return false; /* a DNS name with four labels */
		}
		if (o[0] == 10 || o[0] == 127)
			return true;
		if (o[0] == 172 && o[1] >= 16 && o[1] <= 31)
			return true;
		if ((o[0] == 192 && o[1] == 168) || (o[0] == 169 && o[1] == 254))
			return true;
		return o[0] == 100 && o[1] >= 64 && o[1] <= 127;
	}
	if (h.contains(':')) {
		/* IPv6; QUrl::host() gives it without brackets */
		const QString v6 = QString(h).remove('[').remove(']');
		return v6 == "::1" || v6.startsWith("fe80:") || v6.startsWith("fc") || v6.startsWith("fd");
	}
	return !h.contains('.'); /* a bare machine name, e.g. "nas" */
}

/* Does this CTD OBS reach CTD Relay from another network? Yes when the Relay address typed in the dock isn't a LAN
 * host. Then its stream goes over SRT: RTMP (1935) stays on the LAN, and the OBS computer never opens a port. */
bool relayOffLan(const QString &relayAddress)
{
	const QUrl relay = QUrl::fromUserInput(relayAddress.trimmed());
	return relay.isValid() && !relay.host().isEmpty() && !isLanHost(relay.host());
}

/* An SRT address CTD Relay gave that another network can reach: srt:// with a public host. Used as given (its
 * stream id carries the key and its passphrase the encryption); never rewritten. */
bool srtReachableOffLan(const QString &srtUrl)
{
	const QUrl url(srtUrl);
	return url.isValid() && url.scheme() == "srt" && !url.host().isEmpty() && !isLanHost(url.host());
}

/* What may be shown or logged of an SRT address: its host and port. The query holds the key and the passphrase. */
QString srtShown(const QString &srtUrl)
{
	const QUrl url(srtUrl);
	const QString host = url.host().contains(':') ? "[" + url.host() + "]" : url.host(); /* IPv6 */
	return url.port() > 0 ? QString("srt://%1:%2").arg(host).arg(url.port()) : "srt://" + host;
}

/* The SRT passphrase in an address; empty when it has none. */
QString srtPassphrase(const QString &srtUrl)
{
	return QUrlQuery(QUrl(srtUrl)).queryItemValue("passphrase", QUrl::FullyDecoded);
}

/* The vertical canvas built into CTD OBS (ctd-vertical-canvas) lets other plugins set its stream output through these
 * procs. Stock OBS and Aitum's own plugins don't have them. */
bool ctdVerticalCanvasAvailable()
{
	calldata_t cd = {};
	const bool found = proc_handler_call(obs_get_proc_handler(), "ctd_vertical_get_output", &cd);
	calldata_free(&cd);
	return found;
}

/* True while the vertical canvas's stream is running (CTD OBS reports it as "active"; false when not detectable). */
bool ctdVerticalStreaming()
{
	calldata_t cd = {};
	const bool active = proc_handler_call(obs_get_proc_handler(), "ctd_vertical_get_output", &cd) &&
			    calldata_bool(&cd, "active");
	calldata_free(&cd);
	return active;
}

/* Sets the vertical canvas's stream output (custom RTMP) and saves it; no dialog. False with a reason on failure. */
bool setCtdVerticalOutput(const QString &server, const QString &key, QString &error)
{
	calldata_t cd = {};
	calldata_set_string(&cd, "server", server.toUtf8().constData());
	calldata_set_string(&cd, "key", key.toUtf8().constData());
	bool ok = false;
	if (!proc_handler_call(obs_get_proc_handler(), "ctd_vertical_set_output", &cd)) {
		error = uiText("Relay.VerticalNotLoaded");
	} else {
		ok = calldata_bool(&cd, "success");
		error = QString::fromUtf8(calldata_string(&cd, "error"));
	}
	calldata_free(&cd);
	return ok;
}

/* OBS's own Twitch "Dual Format" / Enhanced Broadcasting (multitrack video) sends straight to Twitch from OBS, so a
 * stream to CTD Relay isn't what goes out. */
bool obsMultitrackEnabled()
{
	config_t *profile = obs_frontend_get_profile_config();
	return profile && config_get_bool(profile, "Stream1", "EnableMultitrackVideo");
}

/* The vertical canvas Aitum Stream Suite (or anything else) made with OBS's canvas API: overlay-sources.hpp */
using ov::canvasCurrentScene;
using ov::findVerticalCanvas;

/* ---- A stream to CTD Relay has to be H.264 + AAC (relay-encoder.h): the pre-flight check and "Send stream" ---- */

/* The profile setting that remembers the server "Send stream" set, so the check knows the stream is CTD Relay's. */
constexpr const char *kRelaySection = "CTD";
constexpr const char *kRelayServerKey = "RelayStreamServer";
/* what ctd_vertical_set_output names the vertical canvas's output it sets */
constexpr const char *kCtdVerticalOutputName = "CTD Relay";

struct StreamCodecs {
	std::string video; /* libobs codec strings ("h264", "hevc", "aac", ...); empty when not known */
	std::string audio;
};

bool encoderAvailable(void *, const char *id)
{
	return obs_get_encoder_codec(id) != nullptr;
}

std::string codecOf(const char *encoderId)
{
	const char *codec = encoderId && *encoderId ? obs_get_encoder_codec(encoderId) : nullptr;
	return codec ? codec : "";
}

/* the codec of the first of these encoders (by name) that exists */
std::string codecOfNamed(std::initializer_list<const char *> names)
{
	for (const char *name : names) {
		obs_encoder_t *encoder = obs_get_encoder_by_name(name);
		if (!encoder)
			continue;
		const char *codec = obs_encoder_get_codec(encoder);
		std::string out = codec ? codec : "";
		obs_encoder_release(encoder);
		return out;
	}
	return std::string();
}

std::string profileString(const char *section, const char *key)
{
	config_t *profile = obs_frontend_get_profile_config();
	const char *value = profile ? config_get_string(profile, section, key) : nullptr;
	return value ? value : "";
}

bool advancedOutputMode()
{
	return profileString("Output", "Mode") == "Advanced";
}

/* What the profile's settings say a stream will be. The vertical canvas builds its encoder from these each time it
 * starts; OBS's own stream encoders are built from them when OBS sets up its outputs. */
StreamCodecs configuredStreamCodecs()
{
	StreamCodecs out;
	if (advancedOutputMode()) {
		out.video = codecOf(profileString("AdvOut", "Encoder").c_str());
		out.audio = codecOf(profileString("AdvOut", "AudioEncoder").c_str());
		return out;
	}
	switch (relay_simple_codec(profileString("SimpleOutput", "StreamEncoder").c_str())) {
	case RELAY_CODEC_H264:
		out.video = "h264";
		break;
	case RELAY_CODEC_HEVC:
		out.video = "hevc";
		break;
	case RELAY_CODEC_AV1:
		out.video = "av1";
		break;
	default:
		break;
	}
	const std::string audio = profileString("SimpleOutput", "StreamAudioEncoder");
	if (!audio.empty())
		out.audio = audio == "opus" ? "opus" : "aac";
	return out;
}

/* What OBS's main stream really is: the encoders on the running stream while live; else the ones OBS's frontend
 * has built for the next stream (they follow the settings only once OBS rebuilds its outputs); else the settings. */
StreamCodecs mainStreamCodecs()
{
	StreamCodecs out;
	if (obs_frontend_streaming_active()) {
		obs_output_t *output = obs_frontend_get_streaming_output();
		obs_encoder_t *video = output ? obs_output_get_video_encoder(output) : nullptr;
		obs_encoder_t *audio = output ? obs_output_get_audio_encoder(output, 0) : nullptr;
		const char *videoCodec = video ? obs_encoder_get_codec(video) : nullptr;
		const char *audioCodec = audio ? obs_encoder_get_codec(audio) : nullptr;
		out.video = videoCodec ? videoCodec : "";
		out.audio = audioCodec ? audioCodec : "";
		if (output)
			obs_output_release(output);
	}
	const bool advanced = advancedOutputMode();
	if (out.video.empty())
		out.video = advanced ? codecOfNamed({"advanced_video_stream"}) : codecOfNamed({"simple_video_stream"});
	if (out.audio.empty())
		out.audio = advanced ? codecOfNamed({"adv_stream_audio", "adv_stream_audio_0"})
				     : codecOfNamed({"simple_aac", "simple_opus"});
	const StreamCodecs configured = configuredStreamCodecs();
	if (out.video.empty())
		out.video = configured.video;
	if (out.audio.empty())
		out.audio = configured.audio;
	return out;
}

unsigned streamIssues(const StreamCodecs &codecs)
{
	return relay_stream_issues(codecs.video.c_str(), codecs.audio.c_str());
}

/* "HEVC", "AV1", ... for the dock */
QString codecLabel(const std::string &codec)
{
	return QString::fromUtf8(relay_video_codec_label(codec.c_str()));
}

/* the vertical canvas's stream output as CTD OBS reports it (ctd_vertical_get_output; never the key) */
struct VerticalOutput {
	bool configured = false;
	bool enabled = false;
	bool active = false;
	QString name;
	QString server;
	bool ownEncoder = false; /* the canvas's own encoder settings are on (newer canvases only) */
	QString videoEncoder;    /* the encoder id its stream uses at the next start; empty on older canvases */
	/* the output "Send stream" set, switched on */
	bool toRelay() const { return configured && enabled && name == kCtdVerticalOutputName; }
	/* the codec of the canvas's own encoder when it isn't H.264; empty when it follows the profile, is H.264, or
	 * isn't known */
	std::string ownNonH264Codec() const
	{
		if (!ownEncoder || videoEncoder.isEmpty())
			return std::string();
		const char *codec = obs_get_encoder_codec(videoEncoder.toUtf8().constData());
		return codec && *codec && strcmp(codec, "h264") != 0 ? std::string(codec) : std::string();
	}
	/* only a canvas that sends video_encoder also has ctd_vertical_use_profile_encoder, and a proc can't be looked
	 * up here without calling it */
	bool canFollowProfile() const { return !videoEncoder.isEmpty(); }
};

VerticalOutput ctdVerticalOutput()
{
	VerticalOutput out;
	calldata_t cd = {};
	if (proc_handler_call(obs_get_proc_handler(), "ctd_vertical_get_output", &cd)) {
		out.configured = calldata_bool(&cd, "configured");
		out.enabled = calldata_bool(&cd, "enabled");
		out.active = calldata_bool(&cd, "active");
		out.name = QString::fromUtf8(calldata_string(&cd, "name"));
		out.server = QString::fromUtf8(calldata_string(&cd, "server"));
		out.ownEncoder = calldata_bool(&cd, "own_encoder");
		out.videoEncoder = QString::fromUtf8(calldata_string(&cd, "video_encoder"));
	}
	calldata_free(&cd);
	return out;
}

/* Has the vertical canvas follow the profile's stream encoder (it keeps its own settings for later). The canvas
 * refuses while its stream is live. False when this canvas doesn't have the proc. */
bool ctdVerticalUseProfileEncoder(bool &success, QString &error)
{
	calldata_t cd = {};
	const bool found = proc_handler_call(obs_get_proc_handler(), "ctd_vertical_use_profile_encoder", &cd);
	if (found) {
		success = calldata_bool(&cd, "success");
		error = QString::fromUtf8(calldata_string(&cd, "error"));
	}
	calldata_free(&cd);
	return found;
}

/* The codecs on the vertical canvas's stream while it runs; empty when it doesn't. The canvas hands out its outputs
 * through Aitum's proc, by canvas size and output name. */
StreamCodecs verticalLiveCodecs(const QString &outputName)
{
	StreamCodecs out;
	struct obs_video_info ovi = {};
	obs_canvas_t *canvas = findVerticalCanvas();
	const bool sized = canvas && obs_canvas_get_video_info(canvas, &ovi);
	if (canvas)
		obs_canvas_release(canvas);
	/* by the vertical canvas's size, then whichever canvas the plugin lists first */
	for (int attempt = sized ? 0 : 1; attempt < 2 && out.video.empty(); attempt++) {
		calldata_t cd = {};
		calldata_set_int(&cd, "width", attempt == 0 ? ovi.base_width : 0);
		calldata_set_int(&cd, "height", attempt == 0 ? ovi.base_height : 0);
		calldata_set_string(&cd, "name", outputName.toUtf8().constData());
		obs_output_t *output = nullptr;
		if (proc_handler_call(obs_get_proc_handler(), "aitum_vertical_get_stream_output", &cd))
			output = static_cast<obs_output_t *>(calldata_ptr(&cd, "output"));
		calldata_free(&cd);
		if (output && obs_output_active(output)) {
			obs_encoder_t *video = obs_output_get_video_encoder(output);
			obs_encoder_t *audio = obs_output_get_audio_encoder(output, 0);
			const char *videoCodec = video ? obs_encoder_get_codec(video) : nullptr;
			const char *audioCodec = audio ? obs_encoder_get_codec(audio) : nullptr;
			out.video = videoCodec ? videoCodec : "";
			out.audio = audioCodec ? audioCodec : "";
		}
		if (output)
			obs_output_release(output); /* the proc gives a reference */
	}
	return out;
}

/* OBS's main stream when it is a custom RTMP server; empty for a platform service (Twitch, YouTube, ...). */
QString mainCustomServer()
{
	obs_service_t *service = obs_frontend_get_streaming_service(); /* not a new reference */
	if (!service || strcmp(obs_service_get_id(service), "rtmp_custom") != 0)
		return QString();
	obs_data_t *settings = obs_service_get_settings(service);
	const QString server = str(settings, "server");
	obs_data_release(settings);
	return server;
}

/* Does OBS's main stream go to CTD Relay? Yes when its server is the one "Send stream" set (remembered in the
 * profile). A stream set before that was remembered, or by hand, counts when it goes to CTD Relay's own host: the
 * address in the dock, or the vertical canvas's "CTD Relay" output. */
bool mainStreamGoesToRelay(const QString &relayAddress, const VerticalOutput &vertical)
{
	const QString server = mainCustomServer();
	if (server.isEmpty())
		return false;
	const std::string sent = profileString(kRelaySection, kRelayServerKey);
	if (!sent.empty() && server == QString::fromUtf8(sent.c_str()))
		return true;
	const QString host = QUrl(server).host().toLower();
	if (host.isEmpty())
		return false;
	const QString relay = relayAddress.trimmed();
	if (!relay.isEmpty() && QUrl::fromUserInput(relay).host().toLower() == host)
		return true;
	return vertical.configured && vertical.name == kCtdVerticalOutputName &&
	       QUrl(vertical.server).host().toLower() == host;
}

void rememberRelayServer(const QString &server)
{
	config_t *profile = obs_frontend_get_profile_config();
	if (!profile)
		return;
	config_set_string(profile, kRelaySection, kRelayServerKey, server.toUtf8().constData());
	config_save_safe(profile, "tmp", nullptr);
}

/* Constant bitrate, where the encoder has it (Apple's VideoToolbox doesn't on Intel Macs). */
bool encoderOffersCbr(const char *encoderId)
{
	bool found = false;
	obs_properties_t *props = obs_get_encoder_properties(encoderId);
	obs_property_t *rateControl = props ? obs_properties_get(props, "rate_control") : nullptr;
	if (rateControl && obs_property_get_type(rateControl) == OBS_PROPERTY_LIST &&
	    obs_property_list_format(rateControl) == OBS_COMBO_FORMAT_STRING) {
		const size_t count = obs_property_list_item_count(rateControl);
		for (size_t i = 0; i < count && !found; i++) {
			const char *value = obs_property_list_item_string(rateControl, i);
			found = value && strcmp(value, "CBR") == 0;
		}
	}
	if (props)
		obs_properties_destroy(props);
	return found;
}

/* what makeStreamRelayCompatible() did, for the dock's status line and the log */
struct RelayFix {
	bool videoSwitched = false; /* the settings now name an H.264 encoder */
	bool audioSwitched = false; /* ... and an AAC one */
	bool noH264 = false;        /* the video isn't H.264 and this machine has no H.264 encoder to switch to */
	bool keyframeSet = false;   /* advanced output: keyint_sec 2 written */
	bool cbrSet = false;        /* advanced output: rate control CBR written */
	bool needsRestart = false;  /* the settings are right, but OBS's stream encoders are still the old ones */
	QString reloadError;        /* why OBS couldn't rebuild them now */
	std::string from;           /* "HEVC", "AV1": what the video was */
};

/* Advanced output: the stream encoder's settings (streamEncoder.json in the profile) get a 2 s keyframe interval
 * (CTD Relay warns about long ones) and CBR. After a change of encoder only the bitrate is carried over: the old
 * encoder's own settings (profile, preset, ...) mean something else, or nothing, to the new one. */
void writeStreamEncoderSettings(const char *encoderId, bool encoderChanged, RelayFix &fix)
{
	char *dir = obs_frontend_get_current_profile_path();
	if (!dir)
		return;
	const std::string path = std::string(dir) + "/streamEncoder.json";
	bfree(dir);
	obs_data_t *old = obs_data_create_from_json_file_safe(path.c_str(), "bak");
	obs_data_t *settings = obs_data_create();
	if (old && !encoderChanged)
		obs_data_apply(settings, old);
	else if (old && obs_data_has_user_value(old, "bitrate"))
		obs_data_set_int(settings, "bitrate", obs_data_get_int(old, "bitrate"));
	obs_data_release(old);
	obs_data_set_int(settings, "keyint_sec", 2);
	const bool cbr = encoderOffersCbr(encoderId);
	if (cbr)
		obs_data_set_string(settings, "rate_control", "CBR");
	if (obs_data_save_json_safe(settings, path.c_str(), "tmp", "bak")) {
		fix.keyframeSet = true;
		fix.cbrSet = cbr;
	}
	obs_data_release(settings);
}

/* OBS builds its stream encoders when it sets up its outputs, not when the settings change. CTD OBS's core can load
 * a profile from a staged folder (ctd_show_apply, the proc Show Profiles uses): loading the active profile's own
 * files again makes it set its outputs up afresh. Stock OBS has no such call. False with a reason when it didn't
 * happen. */
bool reloadActiveProfile(QString &error)
{
	static const char *const files[] = {"basic.ini", "service.json", "streamEncoder.json", "recordEncoder.json"};
	/* reloading the profile rebuilds every output: never while anything runs (recording, replay buffer, virtual
	 * camera, the vertical canvas's or another plugin's outputs), not only a stream. The settings are written
	 * already; the caller reports that a reload is still needed. */
	char why[256];
	if (!show_guard_idle(why, sizeof(why))) {
		error = QString::fromUtf8(why);
		while (error.endsWith('.'))
			error.chop(1);
		return false;
	}
	config_t *profile = obs_frontend_get_profile_config();
	char *dir = obs_frontend_get_current_profile_path();
	char *stage = obs_module_config_path("relay-profile-stage");
	if (!profile || !dir || !stage) {
		bfree(dir);
		bfree(stage);
		error = uiText("Relay.Fix.NoCore");
		return false;
	}
	/* the core finds the profile to load by the name in the staged basic.ini: always the active one's */
	char *name = obs_frontend_get_current_profile();
	if (name && *name)
		config_set_string(profile, "General", "Name", name);
	bfree(name);
	config_save_safe(profile, "tmp", nullptr);
	os_mkdirs(stage);
	for (const char *file : files) {
		const std::string from = std::string(dir) + "/" + file;
		const std::string to = std::string(stage) + "/" + file;
		os_unlink(to.c_str());
		if (os_file_exists(from.c_str()))
			os_copyfile(from.c_str(), to.c_str());
	}
	calldata_t cd = {};
	/* the core's name for it, and the one older cores read */
	calldata_set_string(&cd, "profile", stage);
	calldata_set_string(&cd, "profile_path", stage);
	const bool found = proc_handler_call(obs_get_proc_handler(), "ctd_show_apply", &cd);
	const bool ok = found && calldata_bool(&cd, "success");
	if (!found)
		error = uiText("Relay.Fix.NoCore");
	else if (!ok)
		error = QString::fromUtf8(calldata_string(&cd, "error"));
	calldata_free(&cd);
	/* the staged service.json holds the stream key: never left behind */
	for (const char *file : files)
		os_unlink((std::string(stage) + "/" + file).c_str());
	os_rmdir(stage);
	bfree(dir);
	bfree(stage);
	return ok;
}

/* Makes OBS's stream what CTD Relay can pass on: H.264 video (this machine's hardware encoder, else x264), AAC
 * audio, a 2 s keyframe interval and CBR. The bitrate, resolution and frame rate stay the user's, and an encoder
 * that is H.264 already is kept. The vertical canvas follows the same settings unless it was given its own. Only
 * call it while nothing is streaming. */
RelayFix makeStreamRelayCompatible()
{
	RelayFix fix;
	config_t *profile = obs_frontend_get_profile_config();
	if (!profile)
		return fix;
	const relay_platform_t platform = relay_platform_current();
	relay_video_fix_t video = {};
	if (advancedOutputMode()) {
		const std::string encoder = profileString("AdvOut", "Encoder");
		std::string codec = codecOf(encoder.c_str());
		if (codec.empty()) /* a name OBS itself maps to an encoder (macOS's old "vt_h264_hw") */
			codec = codecOfNamed({"advanced_video_stream"});
		relay_video_fix(encoder.c_str(), codec.c_str(), platform, encoderAvailable, nullptr, &video);
		if (video.needed && video.possible) {
			config_set_string(profile, "AdvOut", "Encoder", video.encoder);
			fix.videoSwitched = true;
		}
		if (video.possible)
			writeStreamEncoderSettings(video.encoder, fix.videoSwitched, fix);

		const std::string audio = profileString("AdvOut", "AudioEncoder");
		std::string audioCodec = codecOf(audio.c_str());
		if (audioCodec.empty())
			audioCodec = codecOfNamed({"adv_stream_audio"});
		const char *aac = relay_audio_is_aac(audioCodec.c_str()) ? nullptr
									 : relay_pick_aac(encoderAvailable, nullptr);
		if (aac) {
			config_set_string(profile, "AdvOut", "AudioEncoder", aac);
			fix.audioSwitched = true;
		}
	} else {
		/* simple output is CBR already, and has no keyframe setting of its own */
		const std::string encoder = profileString("SimpleOutput", "StreamEncoder");
		relay_video_fix_simple(encoder.c_str(), platform, encoderAvailable, nullptr, &video);
		if (video.needed && video.possible) {
			config_set_string(profile, "SimpleOutput", "StreamEncoder", video.encoder);
			fix.videoSwitched = true;
		}
		if (profileString("SimpleOutput", "StreamAudioEncoder") == "opus") {
			config_set_string(profile, "SimpleOutput", "StreamAudioEncoder", "aac");
			fix.audioSwitched = true;
		}
	}
	fix.noH264 = video.needed && !video.possible;
	fix.from = video.from == RELAY_CODEC_HEVC ? "HEVC" : video.from == RELAY_CODEC_AV1 ? "AV1" : "";
	if (fix.videoSwitched || fix.audioSwitched)
		config_save_safe(profile, "tmp", nullptr);
	if (fix.videoSwitched)
		blog(LOG_INFO, "[CTD] relay: video encoder switched to %s (H.264)%s%s: CTD Relay needs H.264",
		     video.encoder, fix.from.empty() ? "" : " from ", fix.from.c_str());
	if (fix.audioSwitched)
		blog(LOG_INFO, "[CTD] relay: audio encoder switched to AAC: CTD Relay needs AAC");
	if (fix.noH264)
		blog(LOG_WARNING, "[CTD] relay: the stream isn't H.264 and there is no H.264 encoder to switch to");

	/* the settings are right now; OBS's own stream encoders may still be the old ones */
	if (!fix.noH264 && streamIssues(mainStreamCodecs()) != 0) {
		const bool reloaded = reloadActiveProfile(fix.reloadError);
		fix.needsRestart = streamIssues(mainStreamCodecs()) != 0;
		if (fix.needsRestart)
			blog(LOG_WARNING,
			     "[CTD] relay: OBS still has the old stream encoder loaded (%s); it needs a restart",
			     reloaded ? "after reloading the profile" : fix.reloadError.toUtf8().constData());
		else
			blog(LOG_INFO, "[CTD] relay: profile reloaded, OBS's stream encoders are H.264 + AAC");
	}
	return fix;
}

/* the dock's status line for it; empty when there is nothing to say */
QString relayFixNote(const RelayFix &fix)
{
	QStringList parts;
	if (fix.videoSwitched)
		parts << uiText("Relay.Fix.VideoSwitched");
	if (fix.noH264)
		parts << uiText("Relay.Fix.NoH264");
	if (fix.audioSwitched)
		parts << uiText("Relay.Fix.AudioSwitched");
	if (fix.keyframeSet)
		parts << uiText(fix.cbrSet ? "Relay.Fix.KeyframeCbrSet" : "Relay.Ingest.KeyframeSet");
	if (fix.needsRestart) {
		parts << uiText("Relay.Fix.NeedsRestart");
		if (!fix.reloadError.isEmpty())
			parts << uiText("Relay.Fix.ReloadRefused").arg(fix.reloadError);
	}
	return parts.join(" ");
}

/* Long platform messages wrap onto more lines instead of running off the side. */
void wrapLines(QListWidget *list)
{
	list->setWordWrap(true);
	list->setResizeMode(QListView::Adjust);
	list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
}

class MultiStreamDock : public QWidget {
public:
	~MultiStreamDock() override { obs_frontend_remove_event_callback(frontendEvent, this); }

	explicit MultiStreamDock(QWidget *parent) : QWidget(parent)
	{
		ctd::applyTheme(this);
		/* scrolls instead of squashing, so the dock fits (and docks into) any area */
		auto *layout = new QVBoxLayout(ctd::scrollBody(this));
		layout->setSpacing(10);
		layout->addLayout(ctdHeader(this, "relay-64.png", uiText("Relay.Title")));

		/* connection (H18) */
		auto *connection = new QHBoxLayout();
		server_ = new QLineEdit(this);
		server_->setPlaceholderText(MS_SERVER_EXAMPLE);
		connect_ = ctd::button(
			new QPushButton(uiText("Relay.Connect"), this)); /* also Disconnect: never the bright one */
		connection->addWidget(server_, 1);
		connection->addWidget(connect_);
		layout->addLayout(connection);
		status_ = new QLabel(this);
		status_->setWordWrap(true);
		status_->setTextFormat(Qt::PlainText); /* server text (the pairing message): never rich text */
		layout->addWidget(status_);
		action_ = new QLabel(this); /* the outcome of the last thing the user did, kept until the next one */
		action_->setWordWrap(true);
		action_->setProperty("ctdRole", "muted");
		layout->addWidget(action_);
		multitrackWarning_ = new QLabel(uiText("Relay.MultitrackWarning"), this);
		multitrackWarning_->setWordWrap(true);
		ctd::setWarning(multitrackWarning_, true);
		multitrackWarning_->hide();
		layout->addWidget(multitrackWarning_);
		/* pre-flight: a stream to CTD Relay that isn't H.264 + AAC, and the one click that fixes it */
		preflight_ = new QLabel(this);
		preflight_->setWordWrap(true);
		preflight_->setStyleSheet("color: #e5a50a; font-weight: bold;");
		preflight_->hide();
		layout->addWidget(preflight_);
		fixStream_ = ctd::button(new QPushButton(uiText("Relay.Preflight.Fix"), this), ctd::Role::Primary);
		fixStream_->setToolTip(uiText("Relay.Preflight.Fix.Tooltip"));
		fixStream_->hide();
		layout->addWidget(fixStream_);
		approve_ = ctd::button(new QPushButton(uiText("Relay.OpenApproval"), this), ctd::Role::Primary);
		layout->addWidget(approve_);
		/* ask CTD Relay for the OBS permission this connection lacks (API v1.18); hidden unless it does */
		allow_ = ctd::button(new QPushButton(uiText("Relay.Allow"), this), ctd::Role::Primary);
		allow_->hide();
		layout->addWidget(allow_);

		/* profile (H19) */
		auto *profileRow = new QFormLayout();
		profile_ = new QComboBox(this);
		/* a long profile name shortens in the box rather than widening the dock */
		profile_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
		profile_->setMinimumContentsLength(10);
		profileRow->setRowWrapPolicy(QFormLayout::WrapLongRows);
		profileRow->addRow(uiText("Relay.ProfileRow"), profile_);
		layout->addLayout(profileRow);
		/* API v1.6: CTD Live mobile reaches OBS through the hub, only when the user says so (it shares a password) */
		shareObsws_ = new QCheckBox(this);
		shareObsws_->setToolTip(uiText("Relay.ShareObsws.Tooltip"));
		layout->addLayout(ctd::wrappingCheckBox(shareObsws_, uiText("Relay.ShareObsws"), this));
		shareStatus_ = new QLabel(this);
		shareStatus_->setWordWrap(true);
		shareStatus_->setTextFormat(Qt::PlainText); /* carries the server's reply */
		layout->addWidget(shareStatus_);
		session_ = new QLabel(this);
		session_->setWordWrap(true);
		layout->addWidget(session_);
		clock_ = new QLabel(this);                                    /* the hub's shared timecode */
		clock_->setFont(ctd::font(ctd::Face::Mono, 12, QFont::Bold)); /* a HUD readout */
		clock_->setProperty("ctdRole", "title");
		clock_->setTextInteractionFlags(Qt::TextSelectableByMouse);
		clock_->hide();
		layout->addWidget(clock_);

		/* incoming feeds: the Feeds dock (feeds, issues, sync groups) and its servers belong to CTD Relay */
		auto *feedsRow = new QHBoxLayout();
		auto *openFeeds = ctd::button(new QPushButton(uiText("Relay.OpenFeeds"), this));
		openFeeds->setToolTip(uiText("Relay.OpenFeeds.Tooltip"));
		auto *feedServers = ctd::button(new QPushButton(uiText("Relay.FeedServers"), this));
		feedServers->setToolTip(uiText("Relay.FeedServers.Tooltip"));
		feedsRow->addWidget(openFeeds, 1);
		feedsRow->addWidget(feedServers, 1);
		layout->addLayout(feedsRow);
		connect(openFeeds, &QPushButton::clicked, this, [] { ctd_feeds_dock_show(); });
		connect(feedServers, &QPushButton::clicked, this, [] { ctd_servers_dialog_open(); });

		/* show profiles (T12): hidden on stock OBS */
		showProfiles_ = new ShowProfilesSection(this);
		layout->addWidget(showProfiles_);

		/* destinations and alerts (H20, H23, H25) */
		auto *destinationsBox = new QGroupBox(uiText("Relay.Destinations"), this);
		auto *destinationsLayout = new QVBoxLayout(destinationsBox);
		destinationsLayout->setSpacing(8);
		destinations_ = new QListWidget(destinationsBox);
		destinations_->setMinimumHeight(96);
		wrapLines(destinations_);
		destinationsLayout->addWidget(destinations_, 1);
		alerts_ = new QListWidget(destinationsBox);
		alerts_->setMinimumHeight(48);
		alerts_->setMaximumHeight(110);
		wrapLines(alerts_);
		destinationsLayout->addWidget(alerts_);
		route_ = new QPushButton(uiText("Relay.Route"), destinationsBox);
		ctd::button(route_, ctd::Role::Primary);
		/* room for the primary button's 3 px offset shadow, so it never sits on the list above or the frame below */
		destinationsLayout->addSpacing(4);
		destinationsLayout->addWidget(route_);
		routeReason_ = new QLabel(uiText("Relay.StopStreamingReason"), destinationsBox);
		routeReason_->setWordWrap(true);
		routeReason_->setVisible(false);
		destinationsLayout->addWidget(routeReason_);
		destinationsLayout->addSpacing(3);
		ctd::eyebrowTitle(destinationsBox);
		layout->addWidget(destinationsBox, 1);

		/* overlays (H21, H22) */
		auto *overlaysBox = new QGroupBox(uiText("Relay.Overlays"), this);
		auto *overlaysLayout = new QVBoxLayout(overlaysBox);
		overlaysLayout->setSpacing(8);
		overlays_ = new QListWidget(overlaysBox);
		overlays_->setMinimumHeight(70);
		wrapLines(overlays_);
		overlaysLayout->addWidget(overlays_, 1);
		/* the selected overlay's scenes (meta.scenes): the whole overlay, or one scene as its own source */
		overlayScene_ = new QComboBox(overlaysBox);
		overlayScene_->setToolTip(uiText("Relay.Overlay.SceneTip"));
		overlayScene_->setVisible(false);
		overlaysLayout->addWidget(overlayScene_);
		/* Local network or Public (internet), per CTD Relay profile, and the switch of existing sources (shared
		 * with the CTD Overlays dock) */
		address_ = new ov::AddressPicker(overlaysBox);
		overlaysLayout->addWidget(address_);
		/* stacked, not side by side, so the dock stays narrow enough for a side dock area */
		auto *overlayButtons = new QVBoxLayout();
		overlayButtons->setSpacing(6);
		addOverlay_ = new QPushButton(uiText("Relay.AddOverlay"), overlaysBox);
		addScenesByName_ = new QPushButton(uiText("Relay.AddScenesByName"), overlaysBox);
		addScenesByName_->setToolTip(uiText("Relay.AddScenesByNameTip"));
		addScenesByName_->setVisible(false);
		switchOverlays_ = new QPushButton(uiText("Relay.SwitchOverlays"), overlaysBox);
		ctd::button(addOverlay_);
		ctd::button(addScenesByName_);
		ctd::button(switchOverlays_);
		overlayButtons->addWidget(addOverlay_);
		overlayButtons->addWidget(addScenesByName_);
		overlayButtons->addWidget(switchOverlays_);
		overlaysLayout->addLayout(overlayButtons);
		template_ = new QLineEdit(overlaysBox);
		template_->setPlaceholderText(uiText("Relay.TemplatePlaceholder"));
		askCanvas_ = new QComboBox(overlaysBox);
		askCanvas_->addItem("landscape");
		askCanvas_->addItem("vertical");
		ask_ = new QPushButton(uiText("Relay.Ask"), overlaysBox);
		overlaysLayout->addWidget(template_);
		auto *askRow = new QHBoxLayout();
		askRow->addWidget(askCanvas_, 1);
		ctd::button(ask_);
		askRow->addWidget(ask_);
		overlaysLayout->addLayout(askRow);
		askStatus_ = new QLabel(overlaysBox);
		askStatus_->setWordWrap(true);
		askStatus_->setTextFormat(Qt::PlainText); /* carries CTD Overlay's error text */
		askStatus_->setProperty("ctdRole", "muted");
		overlaysLayout->addWidget(askStatus_);
		ctd::eyebrowTitle(overlaysBox);
		layout->addWidget(overlaysBox);

		/* chat (H24) */
		auto *chatBox = new QGroupBox(uiText("Relay.Chat"), this);
		auto *chatLayout = new QVBoxLayout(chatBox);
		chatLayout->setSpacing(8);
		chat_ = new QTextBrowser(chatBox);
		chat_->setOpenExternalLinks(true);
		chat_->setMinimumHeight(100);
		chatLayout->addWidget(chat_);
		/* the CTD Producer dock has the chat with viewers per platform, filters and a list that holds still */
		auto *producer = ctd::button(new QPushButton(uiText("Relay.OpenProducer"), chatBox));
		producer->setToolTip(uiText("Relay.OpenProducer.Tooltip"));
		chatLayout->addWidget(producer, 0, Qt::AlignLeft);
		QObject::connect(producer, &QPushButton::clicked, this, [] {
			calldata_t cd = {};
			proc_handler_call(obs_get_proc_handler(), "ctd_producer_show", &cd);
			calldata_free(&cd);
		});
		ctd::eyebrowTitle(chatBox);
		layout->addWidget(chatBox, 1);

		QObject::connect(connect_, &QPushButton::clicked, this, [this] { connectClicked(); });
		QObject::connect(server_, &QLineEdit::editingFinished, this,
				 [this] { ms_set_server(server_->text().trimmed().toUtf8().constData()); });
		QObject::connect(approve_, &QPushButton::clicked, this,
				 [this] { QDesktopServices::openUrl(QUrl(approveUrl_)); });
		QObject::connect(allow_, &QPushButton::clicked, this, [this] {
			/* doesn't wait: the request's state shows from the next snapshot on */
			ms_request_scopes("obs:write", obs_module_text("Relay.Allow.Reason"));
			lastSeq_ = UINT64_MAX;
			refresh();
		});
		QObject::connect(shareObsws_, &QCheckBox::clicked, this, [this](bool on) { shareClicked(on); });
		QObject::connect(profile_, QOverload<int>::of(&QComboBox::activated), this, [this](int index) {
			ms_set_profile(profile_->itemData(index).toString().toUtf8().constData());
		});
		QObject::connect(route_, &QPushButton::clicked, this, [this] {
			if (streamingBlocked()) {
				updateRoute();
				QMessageBox::information(this, uiText("Common.DialogTitle"),
							 uiText("Relay.StopStreamingReason"));
				return;
			}
			if (ms_managed()) {
				/* supervised: Relay's loopback SRT addresses, never RTMP (docs/supervised.md); off this thread */
				supervised_send_stream_async();
				action_->setText(uiText("Relay.Managed.SendStream"));
				return;
			}
			wantIngest_ = true;
			ms_request_ingest();
			updateRoute();
		});
		QObject::connect(fixStream_, &QPushButton::clicked, this, [this] { fixStreamClicked(); });
		QObject::connect(addOverlay_, &QPushButton::clicked, this, [this] {
			obs_data_t *overlay = selectedOverlay();
			if (overlay)
				addOverlay(overlay, overlayScene_->count() > 0 ? overlayScene_->currentData().toString()
									       : QString());
			else
				QMessageBox::information(this, uiText("Common.DialogTitle"),
							 uiText("Relay.PickOverlayFirst"));
		});
		QObject::connect(addScenesByName_, &QPushButton::clicked, this, [this] {
			obs_data_t *overlay = selectedOverlay();
			if (overlay)
				addScenesByName(overlay);
			else
				QMessageBox::information(this, uiText("Common.DialogTitle"),
							 uiText("Relay.PickOverlayFirst"));
		});
		QObject::connect(overlays_, &QListWidget::currentRowChanged, this, [this] { showScenePicker(); });
		QObject::connect(switchOverlays_, &QPushButton::clicked, this, [this] { switchOverlays(); });
		QObject::connect(ask_, &QPushButton::clicked, this, [this] {
			const QString name = template_->text().trimmed();
			if (name.isEmpty()) {
				QMessageBox::information(this, uiText("Common.DialogTitle"),
							 uiText("Relay.TypeTemplate"));
				return;
			}
			wantCreated_ = true;
			ms_request_overlay(name.toUtf8().constData(), askCanvas_->currentText().toUtf8().constData());
		});

		obs_frontend_add_event_callback(frontendEvent, this);
		auto *timer = new QTimer(this);
		QObject::connect(timer, &QTimer::timeout, this, [this] { refresh(); });
		timer->start(500); /* refresh() does nothing while the dock is hidden, unless an answer is pending */
		/* the clock only runs while the dock is in view (showEvent / hideEvent) */
		clockTimer_ = new QTimer(this);
		QObject::connect(clockTimer_, &QTimer::timeout, this, [this] { showClock(); });
		/* the readout changes every tick: kept at a fixed size (its own, set in showClock) so a new text doesn't ask
		 * the whole main window to lay out again 25 times a second */
		refresh();
	}

	/* in view: catch up on what changed while hidden, and run the clock (a little faster than the frames, so the
	 * frame count doesn't stutter) */
	void showEvent(QShowEvent *event) override
	{
		QWidget::showEvent(event);
		refresh();
		showClock();
		clockTimer_->start(40);
	}

	void hideEvent(QHideEvent *event) override
	{
		QWidget::hideEvent(event);
		clockTimer_->stop();
	}

	/* ctd_relay_show_pairing (CTD OBS's first-run step): the dock in view, ready for CTD Relay's address */
	void showPairing()
	{
		for (QWidget *w = parentWidget(); w; w = w->parentWidget()) {
			if (auto *dock = qobject_cast<QDockWidget *>(w)) {
				dock->setVisible(true);
				dock->raise();
				dock->activateWindow();
				break;
			}
		}
		struct ms_snapshot s;
		ms_snapshot_get(&s);
		const bool linked = s.link != MS_DISCONNECTED;
		ms_snapshot_free(&s);
		if (!linked) {
			server_->setFocus(Qt::OtherFocusReason);
			server_->selectAll();
		}
	}

private:
	void connectClicked()
	{
		struct ms_snapshot s;
		ms_snapshot_get(&s);
		const bool linked = s.link != MS_DISCONNECTED;
		ms_snapshot_free(&s);
		if (linked) {
			ms_disconnect();
		} else {
			const QString server = server_->text().trimmed();
			if (server.isEmpty()) {
				/* there is no default server: pairing without one would wait forever */
				action_->setText(uiText("Relay.TypeAddressFirst").arg(MS_SERVER_EXAMPLE));
				server_->setFocus();
				return;
			}
			ms_set_server(server.toUtf8().constData());
			ms_start_pairing();
		}
	}

	void shareClicked(bool on)
	{
		if (on) {
			const QString server = server_->text().trimmed();
			const QString name = server.isEmpty() ? uiText("Relay.Share.ThisServer") : server;
			QString detail;
			if (relayHasUplink_) {
				/* v1.21: CTD OBS connects out; the password stays on this PC (docs/obs-uplink.md) */
				detail = uiText("Relay.Share.DetailUplink").arg(name);
			} else {
				detail = uiText("Relay.Share.Detail").arg(name);
				if (server.startsWith("https://", Qt::CaseInsensitive))
					detail += "\n\n" + uiText("Relay.Share.Https");
				else
					detail += "\n\n" + uiText("Relay.Share.Http");
			}
			if (QMessageBox::question(this, uiText("Common.DialogTitle"),
						  detail + "\n\n" + uiText("Relay.Share.Question")) !=
			    QMessageBox::Yes) {
				shareObsws_->setChecked(false);
				return;
			}
		}
		ms_set_share_obs_websocket(on);
	}

	/* Run time since the session went live, and the hub's time of day, both as the hub's timecode. */
	void showClock()
	{
		if (!isVisible())
			return;
		struct ms_clock c;
		ms_clock_get(&c);
		if (!c.valid) {
			clock_->hide();
			return;
		}
		char run[32] = "--:--:--:--", utc[32], local[32];
		if (c.run_started_ms > 0)
			ms_timecode(c.now_ms - c.run_started_ms, c.fps, false, run, sizeof(run));
		ms_timecode(c.now_ms, c.fps, true, utc, sizeof(utc));
		ms_timecode(c.now_ms + (int64_t)c.utc_offset_min * 60000, c.fps, true, local, sizeof(local));
		clock_->setText(uiText("Relay.Clock").arg(run, utc, local));
		clock_->setToolTip(uiText("Relay.Clock.Tooltip").arg(c.fps, 0, 'g', 4).arg(c.delay_ms / 2, 0, 'f', 0));
		clock_->show();
		const QSize hint = clock_->sizeHint();
		if (clock_->minimumSize() != hint || clock_->maximumSize() != hint)
			clock_->setFixedSize(hint); /* a fixed-size label's setText stops at the label */
	}

	void refresh()
	{
		/*
		 * Hidden, there is nothing to draw (showEvent catches up), and the pre-flight check also runs at stream start
		 * and stop (frontendEvent). Two things still need the snapshot while hidden, because they act on it rather
		 * than draw it: the route (ingest) request, which sets up OBS's stream, and the overlay CTD Overlay was asked
		 * for, which is added to its canvas. They run until their answer is in.
		 */
		if (!isVisible() && !wantIngest_ && !wantCreated_ && !checkSrt_)
			return;
		/* only for someone using CTD Relay: multitrack goes to Twitch directly instead of through it */
		multitrackWarning_->setVisible(connected_ && obsMultitrackEnabled());
		checkRelayStream(false);
		showProfiles_->refresh();
		struct ms_snapshot s;
		ms_snapshot_get(&s);
		address_->setContext(QString::fromUtf8(s.profile_id), s.overlays);
		if (s.seq != lastSeq_) {
			lastSeq_ = s.seq;
			showConnection(s);
			/* each list is rebuilt only when it changed, so selections and open menus survive the live updates */
			const QString profileId = QString::fromUtf8(s.profile_id);
			if (lastProfiles_.changed(s.profiles) || profileId != lastProfileId_) {
				lastProfileId_ = profileId;
				showProfiles(s);
			}
			if (lastStatus_.changed(s.status))
				showStatus(s);
			if (lastOverlays_.changed(s.overlays))
				showOverlays(s);
		}
		if (s.chat_seq != lastChatSeq_) {
			lastChatSeq_ = s.chat_seq;
			showChat(s);
		}
		if (s.alerts_seq != lastAlertsSeq_) {
			lastAlertsSeq_ = s.alerts_seq;
			showAlerts(s);
		}
		if (s.overlay_seq != lastOverlaySeq_) {
			lastOverlaySeq_ = s.overlay_seq;
			askStatus_->setText(QString::fromUtf8(s.overlay_message));
			ask_->setEnabled(s.overlay_request != MS_OVERLAY_SENDING &&
					 s.overlay_request != MS_OVERLAY_WAITING);
			/* H22: the overlay CTD Overlay just made goes straight onto its canvas */
			if (wantCreated_ && s.overlay_request == MS_OVERLAY_DONE && s.overlay_created) {
				wantCreated_ = false;
				addOverlay(s.overlay_created);
			} else if (s.overlay_request == MS_OVERLAY_FAILED) {
				wantCreated_ = false;
			}
		}
		if (wantIngest_ && s.ingest_seq != lastIngestSeq_) {
			wantIngest_ = false;
			checkSrt_ = false; /* the addresses are set again anyway */
			updateRoute();
			applyIngest(s.ingest);
		} else if (checkSrt_ && s.ingest_seq != lastIngestSeq_) {
			checkSrt_ = false;
			checkSrtPassphrase(s.ingest);
		}
		lastIngestSeq_ = s.ingest_seq;
		ms_snapshot_free(&s);
	}

	static void frontendEvent(enum obs_frontend_event event, void *data)
	{
		if (event != OBS_FRONTEND_EVENT_STREAMING_STARTING && event != OBS_FRONTEND_EVENT_STREAMING_STARTED &&
		    event != OBS_FRONTEND_EVENT_STREAMING_STOPPED)
			return;
		auto *self = static_cast<MultiStreamDock *>(data);
		/* the pre-flight check goes in the log every time a stream starts */
		const bool starting = event == OBS_FRONTEND_EVENT_STREAMING_STARTING;
		QMetaObject::invokeMethod(
			self,
			[self, starting] {
				self->updateRoute();
				self->checkRelayStream(starting);
				if (starting)
					self->startSrtCheck();
			},
			Qt::QueuedConnection);
	}

	/* A stream to CTD Relay over encrypted SRT is refused once Relay's passphrase changes. At stream start, ask CTD
	 * Relay for the profile's addresses again and compare (answered in refresh()). Never logs a passphrase. */
	void startSrtCheck()
	{
		if (!connected_ || wantIngest_ || !mainCustomServer().startsWith("srt://") ||
		    !mainStreamGoesToRelay(server_->text(), ctdVerticalOutput()))
			return;
		checkSrt_ = true;
		ms_request_ingest();
	}

	void checkSrtPassphrase(obs_data_t *ingest)
	{
		const QString server = mainCustomServer();
		if (!ingest || !server.startsWith("srt://"))
			return;
		/* the feed OBS streams: the one with the same stream id (its path and key) */
		const QString streamId = QUrlQuery(QUrl(server)).queryItemValue("streamid", QUrl::FullyDecoded);
		QString current;
		obs_data_array_t *feeds = obs_data_get_array(ingest, "feeds");
		for (size_t i = 0; feeds && i < obs_data_array_count(feeds) && current.isEmpty(); i++) {
			obs_data_t *f = obs_data_array_item(feeds, i);
			const QString url = str(f, "srtUrl");
			if (!streamId.isEmpty() &&
			    QUrlQuery(QUrl(url)).queryItemValue("streamid", QUrl::FullyDecoded) == streamId)
				current = url;
			obs_data_release(f);
		}
		obs_data_array_release(feeds);
		if (current.isEmpty() || srtPassphrase(current) == srtPassphrase(server))
			return; /* another profile, a new key, or SRT off: nothing to compare */
		blog(LOG_WARNING, "[CTD] relay: CTD Relay's SRT passphrase differs from the one OBS streams with");
		action_->setText(uiText("Relay.Ingest.SrtPassphraseChanged"));
	}

	/* The pre-flight check: is a stream that goes to CTD Relay something it can pass on to the platforms (H.264
	 * video, AAC audio)? Shows the warning and "Fix it" when it isn't. Runs with the dock's refresh and when a
	 * stream starts (atStart: logged even when nothing changed since the last look). */
	void checkRelayStream(bool atStart)
	{
		const VerticalOutput vertical = ctdVerticalOutput();
		const bool mainToRelay = mainStreamGoesToRelay(server_->text(), vertical);
		const StreamCodecs configured = configuredStreamCodecs();
		const unsigned configuredIssues = streamIssues(configured);

		StreamCodecs main, verticalCodecs;
		if (mainToRelay)
			main = mainStreamCodecs();
		if (vertical.toRelay() && vertical.active) {
			verticalCodecs = verticalLiveCodecs(vertical.name);
			/* not H.264 although the profile's settings are: the canvas has its own encoder settings, which
			 * only its own settings window changes. Remembered until a vertical stream is fine. */
			if (!verticalCodecs.video.empty())
				verticalOwnVideo_ = (streamIssues(verticalCodecs) & RELAY_ISSUE_VIDEO) &&
								    !(configuredIssues & RELAY_ISSUE_VIDEO)
							    ? verticalCodecs.video
							    : std::string();
		} else if (vertical.toRelay()) {
			verticalCodecs.video = configured.video; /* what it will be built from */
		}
		const unsigned mainIssues = streamIssues(main);
		const unsigned verticalIssues = streamIssues(verticalCodecs);
		const bool live = streamingBlocked();
		/* a canvas with its own non-H.264 encoder, known before it goes live (newer canvases) */
		const std::string ownCodec = vertical.toRelay() ? vertical.ownNonH264Codec() : std::string();
		/* "Fix it" changes the profile's settings and has OBS rebuild its encoders, and has a canvas with
		 * settings of its own follow the profile where it can */
		const bool fixable = mainIssues != 0 ||
				     ((mainToRelay || vertical.toRelay()) && configuredIssues != 0) ||
				     (!ownCodec.empty() && vertical.canFollowProfile());

		QStringList lines;
		if (mainIssues & RELAY_ISSUE_VIDEO)
			lines << uiText("Relay.Preflight.Video").arg(codecLabel(main.video));
		if ((verticalIssues & RELAY_ISSUE_VIDEO) &&
		    (!(mainIssues & RELAY_ISSUE_VIDEO) || verticalCodecs.video != main.video))
			lines << uiText("Relay.Preflight.VerticalVideo").arg(codecLabel(verticalCodecs.video));
		if ((mainIssues | verticalIssues) & RELAY_ISSUE_AUDIO)
			lines << uiText("Relay.Preflight.Audio")
					 .arg(QString::fromStdString((mainIssues & RELAY_ISSUE_AUDIO)
									     ? main.audio
									     : verticalCodecs.audio)
						      .toUpper());
		bool liveShown = false;
		if (!lines.isEmpty()) {
			lines << uiText("Relay.Preflight.Why");
			if (live && fixable) {
				lines << uiText("Relay.Preflight.Live");
				liveShown = true;
			}
		}
		if (!ownCodec.empty()) {
			lines << uiText("Relay.Preflight.VerticalOwn").arg(codecLabel(ownCodec));
			if (live && fixable && !liveShown)
				lines << uiText("Relay.Preflight.Live");
		} else if (!verticalOwnVideo_.empty() && !(configuredIssues & RELAY_ISSUE_VIDEO)) {
			lines << uiText("Relay.Preflight.VerticalOwn").arg(codecLabel(verticalOwnVideo_));
		}

		const QString text = lines.join("\n");
		if (text != preflight_->text())
			preflight_->setText(text);
		preflight_->setVisible(!text.isEmpty());
		fixStream_->setVisible(fixable);
		fixStream_->setEnabled(!live);

		/* the log: once per change, and at every stream start */
		const bool bad = (mainIssues | verticalIssues) != 0 || !ownCodec.empty();
		const std::string state = main.video + "/" + main.audio + " " + verticalCodecs.video + "/" +
					  verticalCodecs.audio + (ownCodec.empty() ? "" : " own " + ownCodec) +
					  (live ? " live" : "");
		if (state == preflightState_ && !atStart)
			return;
		const bool was = preflightBad_;
		preflightState_ = state;
		preflightBad_ = bad;
		if (bad)
			blog(LOG_WARNING,
			     "[CTD] relay: pre-flight%s: main stream %s video / %s audio, vertical stream %s video / "
			     "%s audio; CTD Relay needs H.264 video and AAC audio, or the platforms won't start",
			     live ? " (live)" : "", codecForLog(mainToRelay, main.video),
			     codecForLog(mainToRelay, main.audio),
			     codecForLog(vertical.toRelay(), verticalCodecs.video),
			     codecForLog(vertical.toRelay(), verticalCodecs.audio));
		else if (was || (atStart && (mainToRelay || vertical.toRelay())))
			blog(LOG_INFO,
			     "[CTD] relay: pre-flight%s: the stream to CTD Relay is H.264 video with AAC audio",
			     live ? " (live)" : "");
	}

	/* "not to CTD Relay" for a stream that goes elsewhere, "unknown" for a codec that can't be told yet */
	static const char *codecForLog(bool toRelay, const std::string &codec)
	{
		return !toRelay ? "not to CTD Relay" : codec.empty() ? "unknown" : codec.c_str();
	}

	/* "Fix it": the same change "Send stream" makes, on its own. Never while a stream is running. */
	void fixStreamClicked()
	{
		if (streamingBlocked()) {
			action_->setText(uiText("Relay.Preflight.Live"));
			return;
		}
		QString note = relayFixNote(makeStreamRelayCompatible());
		/* a canvas with its own non-H.264 encoder follows the profile's, which is H.264 now */
		const VerticalOutput vertical = ctdVerticalOutput();
		bool success = false;
		QString error;
		if (vertical.toRelay() && !vertical.ownNonH264Codec().empty() &&
		    !(streamIssues(configuredStreamCodecs()) & RELAY_ISSUE_VIDEO) &&
		    ctdVerticalUseProfileEncoder(success, error)) {
			QString part = success ? uiText("Relay.Fix.VerticalFollowsProfile")
					       : uiText("Relay.Fix.VerticalRefused").arg(error);
			if (success && !error.isEmpty())
				part += " " + error;
			note = note.isEmpty() ? part : note + " " + part;
			if (success)
				blog(LOG_INFO,
				     "[CTD] relay: the vertical canvas now uses the profile's stream encoder%s%s",
				     error.isEmpty() ? "" : ": ", error.toUtf8().constData());
			else
				blog(LOG_WARNING, "[CTD] relay: the vertical canvas kept its own encoder: %s",
				     error.toUtf8().constData());
		}
		action_->setText(note.isEmpty() ? uiText("Relay.Fix.AlreadyOk") : note);
		checkRelayStream(false);
		updateRoute();
	}

	/* OBS's main stream or the vertical canvas's is running: the button would change a live output */
	static bool streamingBlocked() { return obs_frontend_streaming_active() || ctdVerticalStreaming(); }

	/* nothing at all is running (show_guard_idle); else tells the user what to stop and returns false */
	bool outputsIdle()
	{
		char why[256] = "";
		const bool streaming = streamingBlocked();
		if (!streaming && show_guard_idle(why, sizeof(why)))
			return true;
		const QString reason = streaming ? uiText("Relay.StopStreamingReason") : QString::fromUtf8(why);
		QMessageBox::information(this, uiText("Common.DialogTitle"), uiText("Relay.Ingest.NotNow").arg(reason));
		return false;
	}

	void updateRoute()
	{
		const bool blocked = streamingBlocked();
		route_->setEnabled(connected_ && !wantIngest_ && !blocked);
		route_->setToolTip(blocked ? uiText("Relay.StopStreamingReason") : QString());
		routeReason_->setVisible(blocked);
	}

	void showConnection(const ms_snapshot &s)
	{
		if (!server_->hasFocus())
			server_->setText(QString::fromUtf8(s.server));
		/* while paired, the address can't change by accident: leaving the field after a stray keystroke set a new
		 * server, which unpaired OBS mid-show (Disconnect first, as in Settings) */
		server_->setReadOnly(s.link != MS_DISCONNECTED || s.managed);
		QString text = QString::fromUtf8(s.message);
		/* supervised: Relay Pro owns the connection; nothing here pairs, disconnects or shares (read-only line) */
		if (s.managed) {
			text = uiText("Relay.Managed") + "\n" + text;
			/* what Send stream did with each output (an input Relay gives no srtUrl stays unset, with why) */
			char *outputs = supervised_outputs_line();
			if (outputs && *outputs)
				text += "\n" + QString::fromUtf8(outputs);
			bfree(outputs);
		}
		connect_->setVisible(!s.managed);
		shareObsws_->setEnabled(!s.managed);
		approveUrl_ = QString::fromUtf8(s.approve_url);
		const QUrl pairingUrl(approveUrl_);
		/* the address comes from the server: open a web page only */
		bool approvable = s.link == MS_PAIRING && pairingUrl.isValid() &&
				  (pairingUrl.scheme() == "http" || pairingUrl.scheme() == "https");
		/* sending OBS events, or sharing OBS's WebSocket, needs obs:write, which the token may lack */
		const bool needWrite = s.link == MS_CONNECTED &&
				       (s.events_state == MS_EVENTS_NEED_SCOPE ||
					QString::fromUtf8(s.obs_websocket_message) == uiText("Relay.Share.NoScope"));
		if (s.link == MS_CONNECTED) {
			text += " · " + uiText(s.events_live ? "Relay.LiveUpdates" : "Relay.ReconnectingLiveUpdates");
			/* API v1.4: OBS's own events going to the hub */
			if (s.events_state == MS_EVENTS_OK)
				text += " · " + uiText("Relay.Events.Sent").arg(s.events_sent);
			else if (s.events_state == MS_EVENTS_FAILING)
				text += " · " + uiText("Relay.Events.Retrying");
			else if (s.events_state == MS_EVENTS_UNSUPPORTED)
				text += " · " + uiText("Relay.Events.Unsupported");
			else if (s.events_state == MS_EVENTS_NEED_SCOPE)
				text += "\n" + uiText("Relay.Events.NeedScope");
		}
		if (needWrite) {
			const QString approve = QString::fromUtf8(s.upgrade_approve_url);
			const QUrl url(approve);
			if (s.upgrade_state == MS_UPGRADE_PENDING && url.isValid() &&
			    (url.scheme() == "http" || url.scheme() == "https")) {
				/* the same button opens the page where it is approved */
				text += "\n" + uiText("Relay.Allow.Pending");
				approveUrl_ = approve;
				approvable = true;
			} else if (s.upgrade_state == MS_UPGRADE_DENIED) {
				text += "\n" + uiText("RelayFeed.Allow.Denied");
			} else if (s.upgrade_state == MS_UPGRADE_EXPIRED) {
				text += "\n" + uiText("RelayFeed.Allow.Expired");
			} else if (s.upgrade_state == MS_UPGRADE_FAILED) {
				/* a CTD Relay older than 0.2.100 says so here */
				const QString why = QString::fromUtf8(s.upgrade_message);
				text += "\n" + (why.isEmpty() ? uiText("RelayFeed.Allow.Failed") : why);
			}
		}
		status_->setText(text);
		approve_->setVisible(approvable);
		allow_->setVisible(needWrite);
		/* asking, or pending: one request at a time */
		allow_->setEnabled(s.upgrade_state != MS_UPGRADE_ASKING && s.upgrade_state != MS_UPGRADE_PENDING);
		connect_->setText(uiText(s.link != MS_DISCONNECTED ? "Relay.Disconnect" : "Relay.Connect"));
		const bool connected = s.link == MS_CONNECTED;
		shareObsws_->setChecked(s.share_obs_websocket);
		relayHasUplink_ = s.relay_has_uplink;
		QString shareText = QString::fromUtf8(s.obs_websocket_message);
		if (s.share_obs_websocket && s.relay_has_uplink) {
			/* the OBS uplink's own state wins: it is what CTD Live Mobile goes through */
			const QString uplink = uplinkText();
			if (!uplink.isEmpty())
				shareText = uplink;
		}
		shareStatus_->setText(shareText);
		shareStatus_->setVisible(s.link != MS_DISCONNECTED && !shareText.isEmpty());
		profile_->setEnabled(connected && !s.profile_locked);
		connected_ = connected;
		updateRoute();
		addOverlay_->setEnabled(connected);
		addScenesByName_->setEnabled(connected);
		switchOverlays_->setEnabled(connected);
		ask_->setEnabled(connected && s.overlay_request != MS_OVERLAY_SENDING &&
				 s.overlay_request != MS_OVERLAY_WAITING);
	}

	void showProfiles(const ms_snapshot &s)
	{
		profile_->blockSignals(true);
		profile_->clear();
		const size_t count = s.profiles ? obs_data_array_count(s.profiles) : 0;
		for (size_t i = 0; i < count; i++) {
			obs_data_t *p = obs_data_array_item(s.profiles, i);
			const QString status = str(p, "status");
			const QString label =
				uiText("Relay.ProfileItem")
					.arg(str(p, "name"), status.isEmpty() ? uiText("Relay.Offline") : status)
					.arg(obs_data_get_int(p, "live"))
					.arg(obs_data_get_int(p, "destinations"));
			profile_->addItem(label, str(p, "id"));
			if (str(p, "id") == QString::fromUtf8(s.profile_id))
				profile_->setCurrentIndex(profile_->count() - 1);
			obs_data_release(p);
		}
		profile_->blockSignals(false);
	}

	void showStatus(const ms_snapshot &s)
	{
		destinations_->clear();
		if (!s.status) {
			session_->clear();
			return;
		}
		obs_data_t *session = obs_data_get_obj(s.status, "session");
		/* the title in ink; LIVE in magenta (on air); TEST in cyan */
		const QString state = str(session, "status");
		/* only the parts that are there, so an untitled session doesn't start with a stray separator */
		QStringList parts;
		const QString title = str(session, "title").trimmed();
		if (!title.isEmpty())
			parts << QString("<b style='color:#f2fbff'>%1</b>").arg(title.toHtmlEscaped());
		if (state == "live")
			parts << QString("<b style='color:#ff00b8'>%1</b>").arg(uiText("Relay.Session.Live"));
		else if (!state.isEmpty())
			parts << state.toHtmlEscaped();
		if (obs_data_get_bool(session, "testMode"))
			parts << QString("<b style='color:#39e7ff'>%1</b>").arg(uiText("Relay.Session.Test"));
		/* API v1.3: every platform's viewers added up, kept current by stream.status; absent while unknown */
		if (obs_data_has_user_value(session, "viewers"))
			parts << uiText("Relay.Session.Watching")
					 .arg(QString("<b>%1</b>").arg(obs_data_get_int(session, "viewers")));
		obs_data_release(session);
		QString text = parts.join(" · ");

		/* per-feed bitrates, kept current by feed.status */
		obs_data_array_t *feeds = obs_data_get_array(s.status, "feeds");
		for (size_t i = 0; feeds && i < obs_data_array_count(feeds); i++) {
			obs_data_t *f = obs_data_array_item(feeds, i);
			text += QString("%1%2: %3")
					.arg(text.isEmpty() ? QString() : QString("<br>"))
					.arg(str(f, "feed").toHtmlEscaped(),
					     obs_data_get_bool(f, "online")
						     ? uiText("Common.Kbps").arg(obs_data_get_int(f, "bitrateKbps"))
						     : uiText("Relay.Offline"));
			obs_data_release(f);
		}
		obs_data_array_release(feeds);
		session_->setText(text);

		obs_data_array_t *destinations = obs_data_get_array(s.status, "destinations");
		for (size_t i = 0; destinations && i < obs_data_array_count(destinations); i++) {
			obs_data_t *d = obs_data_array_item(destinations, i);
			const bool down = obs_data_get_bool(d, "down");
			const bool live = obs_data_get_bool(d, "live");
			QString line = QString("%1 (%2) — ").arg(str(d, "name"), str(d, "feed"));
			line += down   ? uiText("Relay.Destination.Down")
				: live ? uiText("Relay.Destination.Live")
				       : str(d, "phase");
			obs_data_t *stats = obs_data_get_obj(d, "stats");
			if (stats)
				line += " · " + uiText("Relay.Destination.Stats")
							.arg(obs_data_get_int(stats, "bitrateKbps"))
							.arg(obs_data_get_double(stats, "fps"));
			obs_data_release(stats);
			if (obs_data_get_int(d, "viewers") > 0)
				line += " · " + uiText("Relay.Destination.Viewers").arg(obs_data_get_int(d, "viewers"));
			const QString message = str(d, "message");
			if (!message.isEmpty())
				line += "\n" + message;
			auto *item = new QListWidgetItem(line, destinations_);
			if (down)
				item->setForeground(ctd::tallyRed()); /* beside the word DOWN */
			else if (live)
				item->setForeground(ctd::magenta()); /* on air */
			item->setToolTip(message);
			obs_data_release(d);
		}
		obs_data_array_release(destinations);
	}

	/* H25: "Instagram went down, recovering: …" / "Instagram is back after 41 s", newest first */
	void showAlerts(const ms_snapshot &s)
	{
		alerts_->clear();
		const size_t count = s.alerts ? obs_data_array_count(s.alerts) : 0;
		for (size_t i = count; i > 0; i--) {
			obs_data_t *a = obs_data_array_item(s.alerts, i - 1);
			const QString level = str(a, "level");
			auto *item = new QListWidgetItem(QString("%1  %2").arg(alertTime(a), str(a, "text")), alerts_);
			if (level == "down")
				item->setForeground(ctd::tallyRed());
			else if (level == "up")
				item->setForeground(ctd::cyan()); /* back: verified */
			obs_data_release(a);
		}
		alerts_->setVisible(count > 0);
	}

	/* the alert's time of day, from when it arrived */
	QString alertTime(obs_data_t *alert)
	{
		const qint64 arrived_ms = obs_data_get_int(alert, "ts"); /* os_gettime_ns based */
		const qint64 now_ms = (qint64)(os_gettime_ns() / 1000000);
		return QDateTime::currentDateTime().addMSecs(arrived_ms - now_ms).toString("HH:mm:ss");
	}

	void showOverlays(const ms_snapshot &s)
	{
		const QString selected =
			overlays_->currentItem() ? overlays_->currentItem()->data(Qt::UserRole).toString() : QString();
		/* the list's own signals would rebuild the picker mid-refresh; it is rebuilt once at the end */
		overlays_->blockSignals(true);
		overlays_->clear();
		overlayData_.clear();
		const size_t count = s.overlays ? obs_data_array_count(s.overlays) : 0;
		for (size_t i = 0; i < count; i++) {
			obs_data_t *o = obs_data_array_item(s.overlays, i);
			QString line = QString("%1 (%2×%3, %4) — %5")
					       .arg(str(o, "name"))
					       .arg(obs_data_get_int(o, "width"))
					       .arg(obs_data_get_int(o, "height"))
					       .arg(overlayCanvas(o), str(o, "appName"));
			const size_t scenes = overlayScenes(o).size();
			if (scenes > 1)
				line += " · " + uiText("Relay.Overlay.ScenesCount").arg(scenes);
			if (!obs_data_get_bool(o, "appOnline"))
				line += " " + uiText("Relay.Overlay.Offline");
			auto *item = new QListWidgetItem(line, overlays_);
			item->setData(Qt::UserRole, str(o, "id"));
			if (str(o, "id") == selected)
				overlays_->setCurrentItem(item);
			overlayData_.emplace_back(o); /* owned until the next refresh */
		}
		overlays_->blockSignals(false);
		showScenePicker();
	}

	/* The picker under the list: "Whole overlay (follows the show)", then each scene of the selected overlay. Hidden
	 * when it has no scenes to choose from. Keeps the scene picked while the list refreshes. */
	void showScenePicker()
	{
		const QString picked = overlayScene_->currentData().toString();
		overlayScene_->blockSignals(true);
		overlayScene_->clear();
		obs_data_t *overlay = selectedOverlay();
		const std::vector<OverlayScene> scenes = overlay ? overlayScenes(overlay) : std::vector<OverlayScene>();
		const bool choice = scenes.size() > 1;
		if (choice) {
			overlayScene_->addItem(uiText("Relay.Overlay.WholeOverlay"), QString());
			for (const OverlayScene &scene : scenes) {
				overlayScene_->addItem(scene.name, scene.id);
				if (scene.id == picked)
					overlayScene_->setCurrentIndex(overlayScene_->count() - 1);
			}
		}
		overlayScene_->blockSignals(false);
		overlayScene_->setVisible(choice);
		addScenesByName_->setVisible(choice);
	}

	void showChat(const ms_snapshot &s)
	{
		QString html;
		const size_t count = s.chat ? obs_data_array_count(s.chat) : 0;
		/* the newest 200, as before the client kept 500 for the CTD Producer dock: this box is redrawn whole */
		for (size_t i = count > 200 ? count - 200 : 0; i < count; i++) {
			obs_data_t *envelope = obs_data_array_item(s.chat, i);
			obs_data_t *data = obs_data_get_obj(envelope, "data");
			obs_data_t *user = obs_data_get_obj(data, "user");
			QString color = str(user, "color");
			/* only a colour goes into the style: anything else (CSS such as url(...)) could make Qt read a local
			 * file on the UI thread */
			static const QRegularExpression colorPattern("^(#[0-9A-Fa-f]{3,8}|[A-Za-z]{1,20})$");
			if (!colorPattern.match(color).hasMatch())
				color = "#8ba3af";
			if (obs_data_get_bool(data, "join") || str(data, "kind") == "event") {
				/* API v1.3: "<name> joined" from Instagram/TikTok, and v1.7's kind "event" lines ("<name>
				 * followed"): dimmed so they don't drown the chat */
				QString joined = str(data, "text");
				if (joined.isEmpty())
					joined = uiText("Relay.Chat.Joined").arg(str(user, "name"));
				html += QString("<div style='color:#4a5a63'>[%1] %2</div>")
						.arg(str(data, "platform").toHtmlEscaped(), joined.toHtmlEscaped());
			} else {
				html += QString("<div><span style='color:#8ba3af'>[%1]</span> <b style='color:%2'>%3</b>: "
						"%4</div>")
						.arg(str(data, "platform").toHtmlEscaped(), color.toHtmlEscaped(),
						     str(user, "name").toHtmlEscaped(),
						     str(data, "text").toHtmlEscaped());
			}
			obs_data_release(user);
			obs_data_release(data);
			obs_data_release(envelope);
		}
		chat_->setHtml(html);
		chat_->moveCursor(QTextCursor::End);
	}

	/* H20: OBS's stream set from the profile's ingest, on the user's say-so, never while streaming */
	void applyIngest(obs_data_t *ingest)
	{
		if (!ingest) {
			/* the token may lack ingest:read: offer to ask CTD Relay for it */
			if (QMessageBox::question(this, uiText("Common.DialogTitle"),
						  uiText("Relay.Ingest.NoAccess")) == QMessageBox::Yes) {
				ms_request_scopes("ingest:read", obs_module_text("Relay.Ingest.Reason"));
				action_->setText(uiText("Relay.Ingest.Asked"));
			}
			return;
		}
		/* the stream service changes and the profile may be reloaded: nothing may be running (show_guard_idle, the
		 * guard Show Profiles uses), not only a stream */
		if (!outputsIdle())
			return;
		/* RTMP on the LAN; from another network, SRT as CTD Relay gives it (Relay API v1.22) */
		const bool srt = relayOffLan(server_->text());
		QString landscapeKey, verticalKey, verticalUrl, landscapeSrt, verticalSrt;
		obs_data_array_t *feeds = obs_data_get_array(ingest, "feeds");
		for (size_t i = 0; feeds && i < obs_data_array_count(feeds); i++) {
			obs_data_t *f = obs_data_array_item(feeds, i);
			if (str(f, "feed") == "landscape") {
				landscapeKey = str(f, "streamKey");
				landscapeSrt = str(f, "srtUrl");
			} else if (str(f, "feed") == "vertical") {
				verticalKey = str(f, "streamKey");
				verticalUrl = str(f, "fullUrl");
				verticalSrt = str(f, "srtUrl");
			}
			obs_data_release(f);
		}
		obs_data_array_release(feeds);
		if (landscapeKey.isEmpty()) {
			QMessageBox::warning(this, uiText("Common.DialogTitle"), uiText("Relay.Ingest.NoKey"));
			return;
		}

		/* server + key for OBS's main stream and the vertical canvas's; an SRT address takes an empty key */
		QString server, key, verticalServer, verticalStreamKey;
		const bool hasVertical = !verticalKey.isEmpty();
		if (srt) {
			if (!srtReachableOffLan(landscapeSrt) || (hasVertical && !srtReachableOffLan(verticalSrt))) {
				QString why = uiText("Relay.Ingest.SrtNeedsPublicHost");
				obs_data_t *srtStatus = obs_data_get_obj(ingest, "srt");
				if (landscapeSrt.isEmpty() && srtStatus &&
				    obs_data_has_user_value(srtStatus, "enabled") &&
				    !obs_data_get_bool(srtStatus, "enabled")) {
					const QString reason = str(srtStatus, "reason");
					why = uiText("Relay.Ingest.SrtOff")
						      .arg(reason.isEmpty() ? QString() : " (" + reason + ")");
				}
				obs_data_release(srtStatus);
				blog(LOG_WARNING,
				     "[CTD] relay: not set: CTD Relay is reached from another network, and it "
				     "has no SRT address that network can reach");
				QMessageBox::warning(this, uiText("Common.DialogTitle"),
						     uiText("Relay.Ingest.SrtWhy") + "\n\n" + why);
				return;
			}
			server = landscapeSrt;
			verticalServer = verticalSrt;
			verticalUrl = verticalSrt; /* for Aitum's server field, key left empty */
		} else {
			server = str(ingest, "serverUrl");
			key = landscapeKey;
			if (server.isEmpty()) {
				QMessageBox::warning(this, uiText("Common.DialogTitle"), uiText("Relay.Ingest.NoKey"));
				return;
			}
			/* the vertical feed's server: its full URL without the key, else the main server */
			verticalServer = server;
			if (hasVertical && verticalUrl.endsWith("/" + verticalKey))
				verticalServer = verticalUrl.chopped(verticalKey.size() + 1);
			verticalStreamKey = verticalKey;
		}
		const bool ctdVertical = hasVertical && ctdVerticalCanvasAvailable();

		QString question;
		if (srt) {
			question = uiText("Relay.Ingest.QuestionSrt").arg(srtShown(server));
			question += "\n" + uiText(srtPassphrase(server).isEmpty() ? "Relay.Ingest.SrtPlain"
										  : "Relay.Ingest.SrtEncrypted");
			if (ctdVertical)
				question +=
					"\n\n" + uiText("Relay.Ingest.CtdVerticalSrt").arg(srtShown(verticalServer));
			else if (hasVertical)
				question += "\n\n" + uiText("Relay.Ingest.AitumSrt").arg(srtShown(verticalServer));
		} else {
			question = uiText("Relay.Ingest.Question").arg(server, maskKey(landscapeKey));
			if (ctdVertical)
				question +=
					"\n\n" +
					uiText("Relay.Ingest.CtdVertical").arg(verticalServer, maskKey(verticalKey));
			else if (hasVertical)
				question +=
					"\n\n" + uiText("Relay.Ingest.Aitum").arg(verticalServer, maskKey(verticalKey));
		}
		question += "\n\n" + uiText("Relay.Ingest.Keyframe");
		const StreamCodecs configured = configuredStreamCodecs();
		if (streamIssues(configured) & RELAY_ISSUE_VIDEO)
			question += " " + uiText("Relay.Ingest.WillSwitch").arg(codecLabel(configured.video));
		if (hasVertical)
			question += " " + uiText(ctdVertical ? "Relay.Ingest.KeyframeCtdVertical"
							     : "Relay.Ingest.KeyframeAitum");
		if (obsMultitrackEnabled())
			question += "\n\n" + uiText("Relay.Ingest.Warning").arg(uiText("Relay.MultitrackWarning"));
		if (QMessageBox::question(this, uiText("Common.DialogTitle"), question) != QMessageBox::Yes)
			return;
		/* a stream (or a recording...) may have started while the question was open */
		if (!outputsIdle())
			return;

		obs_data_t *settings = obs_data_create();
		obs_data_set_string(settings, "server", server.toUtf8().constData());
		obs_data_set_string(settings, "key", key.toUtf8().constData());
		/* CTD OBS shows this service as "CTD Relay" in Settings ▸ Stream; stock OBS ignores it */
		obs_data_set_bool(settings, "ctd_relay", true);
		obs_service_t *service = obs_service_create("rtmp_custom", "default_service", settings, nullptr);
		obs_data_release(settings);
		if (!service) {
			QMessageBox::warning(this, uiText("Common.DialogTitle"), uiText("Relay.Ingest.NoService"));
			return;
		}
		obs_frontend_set_streaming_service(service);
		obs_frontend_save_streaming_service();
		obs_service_release(service);

		QString verticalNote;
		bool verticalSet = false;
		bool clipboard = !ctdVertical && !verticalUrl.isEmpty();
		if (ctdVertical) {
			QString error;
			verticalSet = setCtdVerticalOutput(verticalServer, verticalStreamKey, error);
			if (verticalSet) {
				verticalNote = " " + uiText("Relay.Ingest.VerticalSet");
			} else {
				blog(LOG_WARNING, "[CTD] relay: couldn't set the vertical canvas's stream: %s",
				     error.toUtf8().constData());
				clipboard = !verticalUrl.isEmpty();
				verticalNote =
					" " +
					uiText("Relay.Ingest.VerticalFailed")
						.arg(error, clipboard ? uiText("Relay.Ingest.VerticalFailedClipboard")
								      : QString());
			}
		} else if (clipboard) {
			verticalNote = " " + uiText("Relay.Ingest.VerticalClipboard");
		}
		if (clipboard)
			QApplication::clipboard()->setText(verticalUrl);
		/* remembered in the profile, so the pre-flight check knows this stream is CTD Relay's */
		rememberRelayServer(server);
		blog(LOG_INFO, "[CTD] relay: OBS's main stream now goes to the chosen profile%s%s",
		     verticalSet ? ", and the vertical canvas's too" : "",
		     !srt ? "" : (srtPassphrase(server).isEmpty() ? ", over SRT" : ", over encrypted SRT"));
		/* H.264 + AAC, 2 s keyframes, CBR: what CTD Relay can pass on. Last, as it may reload the profile. */
		const QString fixNote = relayFixNote(makeStreamRelayCompatible());
		action_->setText(uiText("Relay.Ingest.Done") + verticalNote +
				 (fixNote.isEmpty() ? QString() : " " + fixNote));
		checkRelayStream(false);
	}

	obs_data_t *selectedOverlay() const
	{
		const int row = overlays_->currentRow();
		return row >= 0 && row < (int)overlayData_.size() ? overlayData_[row].get() : nullptr;
	}

	/* scene: the one of meta.scenes the source shows; empty = the whole overlay, which follows its show. At the
	 * chosen address, or the one CTD Overlay gave when the overlay isn't known there (false). */
	static bool setOverlaySettings(obs_source_t *source, obs_data_t *overlay, const QString &scene,
				       ov::Address address)
	{
		return ov::setSourceSettings(source, overlay, scene, address);
	}

	/* H21: a browser source at the overlay's size, in the current scene of the canvas meta.canvas names (the main
	 * canvas for landscape, the vertical canvas for vertical). sceneId: one of its scenes (meta.scenes), pinned with
	 * scene=<id>; empty = the whole overlay, which follows its show. (overlay-sources.cpp, shared with the CTD
	 * Overlays dock) */
	void addOverlay(obs_data_t *overlay, const QString &sceneId = QString())
	{
		const ov::AddResult added = ov::addToCurrentScene(overlay, sceneId, address_->address());
		if (added.noAddress)
			action_->setText(ov::AddressPicker::unavailableText(address_->address()));
		else if (added.noVertical)
			action_->setText(uiText("Relay.Overlay.NoVerticalCanvas"));
		else if (!added.name.empty())
			action_->setText(
				uiText("Relay.Overlay.Added").arg(QString::fromStdString(added.name), added.where));
		address_->rescan();
	}

	/* Is a source in `scene` already showing this overlay's scene `sceneId` (same slot and canvas, else same name)? */
	static bool sceneHasOverlay(obs_scene_t *scene, obs_data_t *overlay, const QString &sceneId)
	{
		struct Find {
			QString slot, canvas, name, scene;
			bool found = false;
		} find{overlaySlot(overlay), overlayCanvas(overlay), str(overlay, "name"), sceneId};
		obs_scene_enum_items(
			scene,
			[](obs_scene_t *, obs_sceneitem_t *item, void *param) {
				auto *f = static_cast<Find *>(param);
				obs_source_t *source = obs_sceneitem_get_source(item);
				if (strcmp(obs_source_get_unversioned_id(source), "browser_source") != 0)
					return true;
				obs_data_t *priv = obs_source_get_private_settings(source);
				const QString slot = str(priv, kOverlaySlot);
				const bool same = (!slot.isEmpty() && !f->slot.isEmpty()
							   ? slot == f->slot && str(priv, kOverlayCanvas) == f->canvas
							   : str(priv, kOverlayName) == f->name) &&
						  str(priv, kOverlayScene) == f->scene;
				obs_data_release(priv);
				f->found = same;
				return !same;
			},
			&find);
		return find.found;
	}

	/* Each of the overlay's scenes into the OBS scenes of its canvas with the same name ("Starting Soon" for the
	 * scene "Starting Soon" or "starting"; letters and digits only, any case). An OBS scene that already shows that
	 * scene of the overlay is left alone. */
	void addScenesByName(obs_data_t *overlay)
	{
		const std::vector<OverlayScene> scenes = overlayScenes(overlay);
		if (scenes.size() < 2) {
			action_->setText(uiText("Relay.Overlay.NoScenes"));
			return;
		}
		/* the OBS scenes of the overlay's canvas: the main one's, or the vertical canvas's */
		struct Collect {
			std::vector<obs_source_t *> scenes; /* strong references */
		} collect;
		const bool vertical = overlayCanvas(overlay) == "vertical";
		obs_canvas_t *canvas = vertical ? findVerticalCanvas() : nullptr;
		if (vertical && !canvas) {
			action_->setText(uiText("Relay.Overlay.NoVerticalCanvasByName"));
			return;
		}
		if (canvas) {
			obs_canvas_enum_scenes(
				canvas,
				[](void *param, obs_source_t *source) {
					static_cast<Collect *>(param)->scenes.push_back(obs_source_get_ref(source));
					return true;
				},
				&collect);
			obs_canvas_release(canvas);
		} else {
			struct obs_frontend_source_list list = {};
			obs_frontend_get_scenes(&list);
			for (size_t i = 0; i < list.sources.num; i++)
				collect.scenes.push_back(obs_source_get_ref(list.sources.array[i]));
			obs_frontend_source_list_free(&list);
		}

		int added = 0, already = 0;
		QStringList missing;
		for (const OverlayScene &scene : scenes) {
			const QByteArray id = scene.id.toUtf8(), name = scene.name.toUtf8();
			bool matched = false;
			for (obs_source_t *source : collect.scenes) {
				obs_scene_t *obsScene = obs_scene_from_source(source);
				if (!source || !obsScene ||
				    !ctd_overlay_scene_matches(obs_source_get_name(source), id.constData(),
							       name.constData()))
					continue;
				matched = true;
				if (sceneHasOverlay(obsScene, overlay, scene.id)) {
					already++;
					continue;
				}
				const std::string added_name = ov::addSource(obsScene, overlay, scene.id);
				if (added_name.empty())
					continue;
				added++;
				blog(LOG_INFO, "[CTD] relay: added overlay '%s', scene %s, to the OBS scene '%s'",
				     added_name.c_str(), id.constData(), obs_source_get_name(source));
			}
			if (!matched)
				missing << scene.name;
		}
		for (obs_source_t *source : collect.scenes)
			obs_source_release(source);

		QString text = added ? uiText("Relay.Overlay.ScenesByNameAdded").arg(added)
				     : uiText("Relay.Overlay.ScenesByNameNone");
		if (already)
			text += " " + uiText("Relay.Overlay.ScenesByNameAlready").arg(already);
		if (!missing.isEmpty())
			text += " " + uiText("Relay.Overlay.ScenesByNameMissing").arg(missing.join(", "));
		action_->setText(text);
	}

	/* H21: browser sources showing one of the hub's overlays now show this profile's equivalent (meta.slot +
	 * meta.canvas; by name when the overlay has no slot), on the same scene of it (ctd_overlay_scene). A source
	 * pinned to a scene the equivalent overlay doesn't have is left as it is. Never deletes anything. */
	void switchOverlays()
	{
		struct Match {
			MultiStreamDock *dock;
			ov::Address address;
			int switched = 0;
			int kept = 0;
			int otherAddress = 0; /* the equivalent overlay isn't known at the chosen address */
		} match{this, address_->address()};
		obs_enum_sources(
			[](void *param, obs_source_t *source) {
				auto *m = static_cast<Match *>(param);
				if (strcmp(obs_source_get_unversioned_id(source), "browser_source") != 0)
					return true;
				obs_data_t *priv = obs_source_get_private_settings(source);
				const QString slot = str(priv, kOverlaySlot);
				const QString canvas = str(priv, kOverlayCanvas);
				const QString name = str(priv, kOverlayName);
				const QString scene = str(priv, kOverlayScene);
				obs_data_release(priv);
				if (slot.isEmpty() && name.isEmpty())
					return true; /* not one of ours */
				for (const auto &o : m->dock->overlayData_) {
					const QString oSlot = overlaySlot(o.get());
					const bool same = !slot.isEmpty() && !oSlot.isEmpty()
								  ? oSlot == slot && overlayCanvas(o.get()) == canvas
								  : str(o.get(), "name") == name;
					if (!same)
						continue;
					bool hasScene = scene.isEmpty();
					for (const OverlayScene &s : overlayScenes(o.get()))
						hasScene = hasScene || s.id == scene;
					if (hasScene) {
						if (!setOverlaySettings(source, o.get(), scene, m->address))
							m->otherAddress++;
						m->switched++;
					} else {
						m->kept++;
					}
					break;
				}
				return true;
			},
			&match);
		QString text = match.switched ? uiText("Relay.Overlay.Switched").arg(match.switched)
					      : uiText("Relay.Overlay.NoneToSwitch");
		if (match.kept)
			text += " " + uiText("Relay.Overlay.SceneKept").arg(match.kept);
		if (match.otherAddress)
			text += " " + uiText("Relay.Overlay.OtherAddress").arg(match.otherAddress);
		if (match.kept)
			blog(LOG_INFO,
			     "[CTD] relay: kept %d overlay source(s): their scene isn't in this profile's overlay",
			     match.kept);
		if (match.otherAddress)
			blog(LOG_INFO,
			     "[CTD] relay: %d switched overlay source(s) use the address CTD Overlay gave: their overlay "
			     "isn't known at the chosen one",
			     match.otherAddress);
		action_->setText(text);
		address_->rescan();
	}

	struct DataRef {
		obs_data_t *data;
		explicit DataRef(obs_data_t *d) : data(d) {}
		DataRef(const DataRef &) = delete;
		DataRef(DataRef &&other) noexcept : data(other.data) { other.data = nullptr; }
		~DataRef() { obs_data_release(data); }
		obs_data_t *get() const { return data; }
	};

	QLineEdit *server_;
	QPushButton *connect_;
	QLabel *status_;
	QLabel *action_;
	QLabel *multitrackWarning_;
	QLabel *preflight_;
	QPushButton *fixStream_;
	std::string preflightState_; /* what the check last logged about */
	bool preflightBad_ = false;
	std::string verticalOwnVideo_; /* the codec of a vertical stream that wasn't H.264 though the profile's is */
	QPushButton *approve_;
	QPushButton *allow_;
	QCheckBox *shareObsws_;
	bool relayHasUplink_ = false;

	/* the OBS uplink's state, for the share line; empty when there is nothing to say */
	static QString uplinkText()
	{
		struct ul_status u;
		obs_uplink_status(&u);
		switch (u.state) {
		case UL_STATE_CONNECTED:
			return u.sessions > 0 ? uiText("Relay.Uplink.ConnectedSessions").arg(u.sessions)
					      : uiText("Relay.Uplink.Connected");
		case UL_STATE_CONNECTING:
			return uiText("Relay.Uplink.Connecting");
		case UL_STATE_WAITING:
			return uiText("Relay.Uplink.Waiting");
		case UL_STATE_STOPPED:
			switch (u.stop) {
			case UL_STOP_REVOKED:
				return uiText("Relay.Uplink.Revoked");
			case UL_STOP_NO_SCOPE:
				return uiText("Relay.Share.NoScope");
			case UL_STOP_APP_OWNED:
				return uiText("Relay.Uplink.AppOwned");
			case UL_STOP_DUPLICATE:
				return uiText("Relay.Uplink.Duplicate");
			default:
				return uiText("Relay.Uplink.Stopped");
			}
		default:
			return QString();
		}
	}
	QLabel *shareStatus_;
	QComboBox *profile_;
	ShowProfilesSection *showProfiles_;
	QLabel *session_;
	QLabel *clock_;
	QTimer *clockTimer_ = nullptr;
	QListWidget *destinations_;
	QListWidget *alerts_;
	QPushButton *route_;
	QLabel *routeReason_;
	bool connected_ = false;
	QListWidget *overlays_;
	QComboBox *overlayScene_;
	ov::AddressPicker *address_;
	QPushButton *addOverlay_;
	QPushButton *addScenesByName_;
	QPushButton *switchOverlays_;
	QLineEdit *template_;
	QComboBox *askCanvas_;
	QPushButton *ask_;
	QLabel *askStatus_;
	QTextBrowser *chat_;
	QString approveUrl_;
	std::vector<DataRef> overlayData_;
	/* what each list was last built from, held so its address can't be reused by a newer one */
	template<typename T, void (*AddRef)(T *), void (*Release)(T *)> struct Held {
		T *held = nullptr;
		bool changed(T *now)
		{
			if (now == held)
				return false;
			AddRef(now);
			Release(held);
			held = now;
			return true;
		}
		~Held() { Release(held); }
	};
	Held<obs_data_array_t, obs_data_array_addref, obs_data_array_release> lastProfiles_, lastOverlays_;
	Held<obs_data_t, obs_data_addref, obs_data_release> lastStatus_;
	QString lastProfileId_;
	uint64_t lastSeq_ = UINT64_MAX;
	uint64_t lastChatSeq_ = UINT64_MAX;
	uint64_t lastAlertsSeq_ = UINT64_MAX;
	uint64_t lastOverlaySeq_ = UINT64_MAX;
	uint64_t lastIngestSeq_ = 0;
	bool wantIngest_ = false;
	bool wantCreated_ = false;
	bool checkSrt_ = false; /* startSrtCheck() asked for the profile's addresses */
};

} // namespace

static QPointer<MultiStreamDock> relayDock;

/* void ctd_relay_show_pairing(): UI thread only (CTD OBS's first-run step calls it) */
static void procShowPairing(void *, calldata_t *)
{
	if (relayDock)
		relayDock->showPairing();
}

extern "C" void ctd_multistream_dock_register(void)
{
	auto *main = static_cast<QWidget *>(obs_frontend_get_main_window());
	auto *dock = new MultiStreamDock(main);
	if (!obs_frontend_add_dock_by_id("ctd-multistream", obs_module_text("Relay.Title"), dock)) {
		delete dock;
		return;
	}
	relayDock = dock;
	proc_handler_add(obs_get_proc_handler(), "void ctd_relay_show_pairing()", procShowPairing, nullptr);
}
