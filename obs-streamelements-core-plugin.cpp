#include <obs-frontend-api.h>
#include <util/threading.h>
#include <util/platform.h>
#include <util/util.hpp>
#include <util/dstr.hpp>
#include <obs-module.h>
#include <obs-frontend-api.h>
#include <obs.hpp>
#include <obs-config.h>
#include <functional>
#include <sstream>
#include <thread>
#include <mutex>
#include <atomic>
#include <QMainWindow>
#include <QObject>
#include <QEvent>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#endif

#include "json11/json11.hpp"
#include "obs-websocket-api/obs-websocket-api.h"
#include "cef-headers.hpp"

#include "streamelements/audio-wrapper-source.h"
#include "streamelements/Version.generated.hpp"

#define ENABLE_PLUGIN 1

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-streamelements-core", "en-US")
MODULE_EXPORT const char *obs_module_description(void)
{
	return "SE.Live";
}

using namespace std;
using namespace json11;

/* ========================================================================= */

#include <obs-frontend-api.h>
#include "streamelements/SEMain.hpp"
#include "streamelements/SEUtils.hpp"

/* ========================================================================= */

static void log_remaining_objects()
{
	SEVideoCompositionBase::CompositionInfo::
		LogRemainingCompositionInfos();

	obs_enum_sources(
		[](void *, obs_source_t *source) -> bool {
			auto id = obs_source_get_id(source);
			auto name = obs_source_get_name(source);

			blog(LOG_WARNING,
			     "[obs-streamelements-core]: remaining source id '%s', name '%s'",
			     id, name);

			return true;
		},
		nullptr);

	obs_enum_outputs(
		[](void *, obs_output_t *output) -> bool {
			auto id = obs_output_get_id(output);
			auto name = obs_output_get_name(output);

			blog(LOG_WARNING,
			     "[obs-streamelements-core]: remaining output id '%s', name '%s'",
			     id, name);

			return true;
		},
		nullptr);

	obs_enum_encoders(
		[](void *, obs_encoder_t *encoder) -> bool {
			auto id = obs_encoder_get_id(encoder);
			auto name = obs_encoder_get_name(encoder);

			blog(LOG_WARNING,
			     "[obs-streamelements-core]: remaining encoder id '%s', name '%s'",
			     id, name);

			return true;
		},
		nullptr);

	obs_enum_services([](void *, obs_service_t *service) -> bool {
		auto id = obs_service_get_id(service);
		auto name = obs_service_get_name(service);

		blog(LOG_WARNING,
		     "[obs-streamelements-core]: remaining service id '%s', name '%s'",
		     id, name);

		return true;
	}, nullptr);
}

/* ========================================================================= */

#ifdef _WIN32
// DLL-local state is not shared by two copies at different paths. The
// kernel object is shared by those copies, but not by another OBS process.
// We hold a handle, not the mutex lock: there is nothing to wait for.
static HANDLE s_moduleClaim = nullptr;

static bool ClaimModuleForProcess()
{
	const auto name = L"Local\\StreamElements.SE.Live.OBS." +
			  std::to_wstring(GetCurrentProcessId());
	SetLastError(ERROR_SUCCESS);
	const HANDLE claim = CreateMutexW(nullptr, FALSE, name.c_str());
	const DWORD error = GetLastError();

	if (!claim || error == ERROR_ALREADY_EXISTS) {
		if (claim)
			CloseHandle(claim);

		blog(LOG_WARNING,
		     "[obs-streamelements-core]: refusing a second SE.Live module, or could not claim this process (Win32 error %lu)",
		     static_cast<unsigned long>(error));
		return false;
	}

	s_moduleClaim = claim;
	return true;
}
#endif

MODULE_EXPORT bool obs_module_load(void)
{
#if ENABLE_PLUGIN
#ifdef _WIN32
	if (!ClaimModuleForProcess())
		return false;
#endif

	std::string version = GetSEPluginVersionString();

	blog(LOG_INFO, "[obs-streamelements-core]: Version %s",
	     version.c_str());

	obs_register_source(&audio_wrapper_source);
#endif
	return true;
}

//
// ---------------------------------------------------------------------------
// The OBS update-thread race (CORE-786)
// ---------------------------------------------------------------------------
//
// OBSBasic::OBSInit() spawns the update checker BEFORE it tells us the UI is
// ready, and the two are not ordered with respect to each other:
//
//   OBSBasic.cpp:1307   TimedCheckForUpdates() -> new AutoUpdateThread; start()
//   OBSBasic.cpp:1371   OnFirstLoad()          -> FINISHED_LOADING
//
// AutoUpdateThread then reaches back onto the main thread twice:
//
//   1. queryUpdate() does invokeMethod(this, "queryUpdateSlot",
//      Qt::BlockingQueuedConnection), and `this` is the QThread OBJECT, which
//      lives in the main thread. So the update dialog's exec() -- a nested,
//      modal event loop -- runs on the main thread, dispatched by whichever
//      event pump runs next. That pump is frequently one of ours, inside
//      Initialize().
//
//   2. After launching the updater, run() finishes with
//      invokeMethod(App()->GetMainWindow(), "close"), queued. The next pump --
//      again, often ours -- delivers it, so OBSBasic::close() -> closeEvent()
//      -> OBS_FRONTEND_EVENT_EXIT all run NESTED INSIDE our Initialize().
//
// We are then asked to tear down an object graph we are still building. Every
// crash chased under this issue was a destructor touching something
// Initialize() had just created: docks built at 02:48:17, destroyed at
// 02:48:20, `init done` never reached.
//
// Detection: an event filter on the OBS main window watching QEvent::Close.
// Filters on a widget run before that widget's own closeEvent(), and
// closeEvent() is what fires EXIT -- so the flag is set before teardown
// begins. QEvent::Close is the correct signal: the queued call arrives as a
// private QMetaCallEvent carrying no readable method name, so it cannot be
// told apart from any other invokeMethod on the main window.
//
// The flag is deliberately narrow. A close AFTER Initialize() completed is an
// ordinary shutdown and must behave exactly as it always has, or every normal
// exit would leak. Only a close that beats `init done` is poison.
//
static std::atomic<bool> s_initializeCompleted(false);
static std::atomic<bool> s_initializeInProgress(false);
static std::atomic<bool> s_closedBeforeInitCompleted(false);
static std::atomic<bool> s_closeWatcherInstalled(false);

static void NoteObsCloseRequested(const char *source)
{
	if (s_initializeCompleted.load())
		return; // ordinary shutdown

	if (s_closedBeforeInitCompleted.exchange(true))
		return;

	blog(LOG_WARNING,
	     "[obs-streamelements-core]: OBS was asked to close before initialization completed (%s); UI teardown will be suppressed",
	     source);
}

// Declared in SEUtils.hpp; called from every UI teardown site.
bool SEIsUiTeardownSafe()
{
	return !s_closedBeforeInitCompleted.load();
}

void SENoteInitializeCompleted()
{
	s_initializeCompleted.store(true);
}

//
// Pumping the event queue while Initialize() is on the stack is what creates
// the nesting: it delivers the update thread's queued close(), so
// OBSBasic::closeEvent() -> OnEvent(EXIT) runs INSIDE the FINISHED_LOADING
// dispatch. OBSStudioAPI::on_event() iterates `callbacks` with the size
// captured once, every plug-in deregisters during the nested pass, and the
// outer loop then indexes past the end of a shrunken vector and calls through
// garbage -- an AV at on_event+0x4c with no plug-in frames on the stack.
//
// Gating the pump on the caught-close flag was not enough, and could not be:
// that flag is only set while the close is being delivered, by the very pump
// that delivers it. The pump has to be off for the whole of Initialize().
//
// Cost: the central-widget sizing hack in PushCentralWidget() /
// DestroyCurrentCentralWidget() and the dock geometry save/restore rely on
// draining to settle. Without it a dock may be sized wrong at startup. That is
// cosmetic, and confined to initialization.
//
bool SEIsEventPumpAllowed()
{
	return !s_initializeInProgress.load() && SEIsUiTeardownSafe();
}

namespace {
struct StreamElementsInitializeScope {
	StreamElementsInitializeScope()
	{
		s_initializeInProgress.store(true);
	}
	~StreamElementsInitializeScope()
	{
		s_initializeInProgress.store(false);
	}
};
}

class StreamElementsObsCloseWatcher : public QObject {
public:
	StreamElementsObsCloseWatcher(QObject *parent) : QObject(parent) {}

protected:
	bool eventFilter(QObject *watched, QEvent *event) override
	{
		if (event->type() == QEvent::Close)
			NoteObsCloseRequested("QEvent::Close");

		// Observe only. Never consume: OBS must close exactly as it
		// would have without us.
		return QObject::eventFilter(watched, event);
	}
};

static void InstallObsCloseWatcher()
{
	if (s_closeWatcherInstalled.load())
		return;

	auto mainWindow =
		static_cast<QMainWindow *>(obs_frontend_get_main_window());

	if (!mainWindow)
		return; // not up yet; the caller tries again later

	s_closeWatcherInstalled.store(true);

	// Parented to the main window so it dies with it.
	mainWindow->installEventFilter(
		new StreamElementsObsCloseWatcher(mainWindow));

	blog(LOG_INFO,
	     "[obs-streamelements-core]: watching the OBS main window for close");
}

//
// The plug-in's root object. Owned here, by the only code with any business
// owning it: it was a singleton reached through SEMain::GetInstance() from 291
// places, and the last of those was this file creating it (CORE-757).
//
static std::shared_ptr<SEMain> s_main;
static std::atomic<bool> s_startedInitialization{false};
static std::atomic<bool> s_registeredFrontendCallback{false};

void handle_obs_frontend_event(enum obs_frontend_event event, void *data)
{
	SEAsyncCallContextMarker asyncMarker(__FILE__, __LINE__);

	static bool isRunning = true;

	switch (event) {
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
		if (!isRunning || s_startedInitialization.exchange(true))
			return;

		// Belt and braces: obs_module_post_load() usually gets this,
		// but the main window certainly exists by now.
		InstallObsCloseWatcher();

		blog(LOG_INFO, "[obs-streamelements-core]: initializing");

		// Initialize StreamElements plug-in.
		//
		// Scoped so that no event pump can run while this is on the
		// stack; see SEIsEventPumpAllowed() above.
		{
			StreamElementsInitializeScope initializeScope;

			s_main = SEMain::Create();

			s_main->Initialize(static_cast<QMainWindow *>(
				obs_frontend_get_main_window()));
		}

		blog(LOG_INFO, "[obs-streamelements-core]: init done");
		break;
	case OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN:
	case OBS_FRONTEND_EVENT_EXIT:
		if (!isRunning)
			return;

		isRunning = false;

		// Second, independent trigger: a quit path that never sends
		// QEvent::Close still reaches here, and EXIT arriving before
		// `init done` means the same thing.
		NoteObsCloseRequested("OBS_FRONTEND_EVENT_EXIT");

		// OBSStudioAPI::on_event() iterates `callbacks` with the size
		// captured once, and obs_frontend_remove_event_callback()
		// erases from that same vector. When EXIT is dispatched from
		// inside another on_event() -- which is what the update-thread
		// race produces -- removing here shrinks the vector under the
		// outer loop, which then indexes past the end and calls through
		// garbage. Leave the callback registered; `isRunning` above
		// already makes any further event a no-op (CORE-786).
		if (SEIsUiTeardownSafe()) {
			obs_frontend_remove_event_callback(
				handle_obs_frontend_event, nullptr);
		}

		if (!SEIsUiTeardownSafe()) {
			blog(LOG_WARNING,
			     "[obs-streamelements-core]: leaking plug-in state rather than tearing down a half-built object graph");

			// Running the destructors is what corrupts the widget
			// tree, so do not run them at all. The process is
			// exiting and about to be replaced by the updater; a
			// leak is strictly better than a crash.
			//
			// Heap-allocated and never freed, so the refcount
			// never reaches zero and no destructor runs -- not
			// now, and not during static destruction at process
			// exit either. This was SEMain::Leak(),
			// which could only exist while the instance was
			// static.
			if (s_main)
				new std::shared_ptr<SEMain>(s_main);

			s_main = nullptr;
			break;
		}

		// Shutdown StreamElements plug-in
		blog(LOG_INFO, "[obs-streamelements-core]: shutting down");

		s_main = nullptr;
		break;
	default:
		break;
	}
}

MODULE_EXPORT void obs_module_post_load(void)
{
#if ENABLE_PLUGIN
	if (s_registeredFrontendCallback.exchange(true))
		return;

	// Earliest point the main window may exist. The update thread can in
	// principle prompt before FINISHED_LOADING, so install as early as
	// possible; the handler installs again if this was too early.
	InstallObsCloseWatcher();

	obs_frontend_add_event_callback(handle_obs_frontend_event, nullptr);

	/*
	auto vendor = obs_websocket_register_vendor("obs-streamelements-core");
	if (!vendor)
		return;

	auto emit_event_request_cb = [](obs_data_t *request_data, obs_data_t *,
					void *) {
		const char *event_name =
			obs_data_get_string(request_data, "event_name");
		if (!event_name)
			return;

		OBSDataAutoRelease event_data =
			obs_data_get_obj(request_data, "event_data");
		const char *event_data_string =
			event_data ? obs_data_get_json(event_data) : "{}";
	};

	if (!obs_websocket_vendor_register_request(
		    vendor, "emit_event", emit_event_request_cb, nullptr))
		blog(LOG_WARNING,
		     "[obs-streamelements-core]: Failed to register obs-websocket request emit_event");
	*/
#endif
}

MODULE_EXPORT void obs_module_unload(void)
{
#if ENABLE_PLUGIN
	log_remaining_objects();

	//
	// The services audit used to run here. It reports from the end of
	// Shutdown() now, where the container is released: same question,
	// asked at a point that can tell a service released on time from one
	// released while the root was being destroyed.
	//
	blog(LOG_INFO, "[obs-streamelements-core]: shutdown complete");

	SETRACE_DUMP();
#ifdef _WIN32
	CloseHandle(s_moduleClaim);
	s_moduleClaim = nullptr;
#endif
#endif
}
