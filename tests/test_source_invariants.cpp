// Source-invariant regression gate.
//
// Reads production source files and asserts that specific buggy
// patterns identified in the crash-bug review are absent. These checks
// run in milliseconds and require no OBS / Qt / CEF dependencies.
//
// Each invariant references the bug it guards against; if a future edit
// re-introduces the pattern, the test fails with a clear message.

#include "source_paths.hpp"

#include <cassert>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>
#include <algorithm>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <string>

static int failures = 0;

static std::string slurp(const std::string &relpath)
{
	std::string full = std::string(se_tests::kRepoRoot) + "/" + relpath;
	std::ifstream in(full);
	if (!in) {
		std::fprintf(stderr, "FATAL: cannot open %s\n", full.c_str());
		std::exit(2);
	}
	std::stringstream ss;
	ss << in.rdbuf();
	return ss.str();
}

static std::size_t count_matches(const std::string &haystack,
				 const std::regex &re)
{
	auto begin = std::sregex_iterator(haystack.begin(), haystack.end(), re);
	auto end = std::sregex_iterator();
	return static_cast<std::size_t>(std::distance(begin, end));
}

static void check(bool cond, const char *msg)
{
	if (!cond) {
		std::fprintf(stderr, "FAIL: %s\n", msg);
		++failures;
	}
}

// --- C2: IsMatchingIndex must compare with ==, not assign with =.
//
// The original line was:  return m_index = index;
// which assigns and returns truthy/falsy of the assigned value rather
// than comparing. The fix is:  return m_index == index;
static void check_c2_video_encoder_template_match()
{
	auto src = slurp("streamelements/SEOutput.hpp");

	// The buggy assignment form must be gone. Match `m_index` followed
	// by `=` with no neighbouring `=` (i.e. real assignment, not `==`).
	std::regex bad(R"(return\s+m_index\s*=\s*[^=])");
	check(count_matches(src, bad) == 0,
	      "C2: SEOutput.hpp must not assign to m_index in IsMatchingIndex "
	      "(should be `return m_index == index;`)");

	// And the correct comparison form must be present.
	std::regex good(R"(return\s+m_index\s*==\s*index\s*;)");
	check(count_matches(src, good) >= 1,
	      "C2: SEOutput.hpp must contain `return m_index == index;`");
}

// --- C4: self-assignment of cefClientId in batchInvokeSeries leaves
// the field holding uninitialised heap memory which is then routed back
// to CEF clients as a callback id.
static void check_c4_no_self_assign_cefclientid()
{
	//
	// Both halves of the split handler: the async-call context is built by
	// the base and read by InvokeHandler in the derived file, so checking
	// one of them would pass for the wrong reason.
	//
	const char *const files[] = {
		"streamelements/SEApiMessageHandlerBase.cpp",
		"streamelements/SEApiMessageHandler.cpp",
	};

	std::regex bad(
		R"(context\s*->\s*cefClientId\s*=\s*context\s*->\s*cefClientId)");

	for (const char *const file : files)
		check(count_matches(slurp(file), bad) == 0,
		      "C4: the API handler sources must not contain "
		      "`context->cefClientId = context->cefClientId` "
		      "(self-assign)");
}

// --- C5: CefParseJSON returns null on malformed input. The result must
// not be passed straight into CefListValue::SetValue without a null
// check, because that dereferences a null CefRefPtr.
static void check_c5_cefparsejson_null_guarded()
{
	//
	// The parse happens in the dispatcher, which is the base half.
	//
	auto src = slurp("streamelements/SEApiMessageHandlerBase.cpp");

	// The fix guards parsedValue against null before SetValue.
	// We assert one of two acceptable patterns:
	//   (a) an `if (!parsedValue ...) ...` near a CefParseJSON call, or
	//   (b) the parsed value is replaced with a default null CefValue.
	std::regex parseCall(R"(CefParseJSON\s*\()");
	check(count_matches(src, parseCall) >= 1,
	      "C5: expected at least one CefParseJSON call site to validate");

	// Acceptable guard: a null check on parsedValue between the
	// CefParseJSON call and the SetValue call.
	std::regex guarded(
		R"(CefParseJSON[\s\S]{0,400}?if\s*\(\s*!\s*parsedValue\b)");
	check(count_matches(src, guarded) >= 1,
	      "C5: CefParseJSON result must be null-checked before being passed to SetValue");
}

// --- C6: audio encoder bounds check must use `>=`, not `>`. The array
// has MAX_AUDIO_MIXES slots, valid indices are [0, MAX_AUDIO_MIXES).
static void check_c6_audio_encoder_bounds()
{
	auto src = slurp("streamelements/SEAudioComposition.cpp");

	std::regex bad(R"(if\s*\(\s*index\s*>\s*MAX_AUDIO_MIXES\s*\))");
	check(count_matches(src, bad) == 0,
	      "C6: audio encoder bound check must use `>=`, not `>` "
	      "(`if (index > MAX_AUDIO_MIXES)` allows one-past-end access)");

	std::regex good(R"(if\s*\(\s*index\s*>=\s*MAX_AUDIO_MIXES\s*\))");
	check(count_matches(src, good) >= 2,
	      "C6: expected `if (index >= MAX_AUDIO_MIXES)` in both streaming "
	      "and recording audio encoder accessors");
}

// --- C10: the `setCurrentProfile` API handler was registered twice, so
// the first registration was silently overwritten. Assert it now
// appears exactly once.
static void check_c10_no_duplicate_handler_setcurrentprofile()
{
	auto src = slurp("streamelements/SEApiMessageHandler.cpp");

	std::regex reg(R"(API_HANDLER_BEGIN\(\"setCurrentProfile\"\))");
	std::size_t count = count_matches(src, reg);
	if (count != 1) {
		std::fprintf(
			stderr,
			"FAIL: C10: setCurrentProfile is registered %zu time(s); expected exactly 1\n",
			count);
		++failures;
	}
}

// --- Menu manager must not be dereferenced unguarded in Initialize().
//
// Initialize() calls QApplication::sendPostedEvents() a few lines above,
// which runs deferred deletes, frontend callbacks and any modal dialog's own
// event loop while Initialize() is still on the stack. Observed in the field:
// OBS held OBSInit open in its modal update dialog for minutes, and by the
// time the next line ran m_menuManager was null. UpdateInternal then faulted
// on a null `this` at its own `if (!m_menu)` guard -- SYNC_ACCESS() locks a
// static mutex and touches no member, so that guard is the first read through
// `this`, which makes the null check the crash site instead of the
// protection.
//
// Minidump, pid 47436:
//   UpdateInternal+0x54  mov rcx,[rsi+18h]  rsi=0  ->  read of 0x18
static void check_menu_manager_update_guarded()
{
	auto src = slurp("streamelements/SEMain.cpp");

	// Every occurrence must be the guarded one. Counting both forms and
	// comparing is what distinguishes them: the call sits on its own line
	// under the guard, so a pattern anchored on the call alone matches the
	// guarded form too and proves nothing.
	std::regex any_call(R"(m_menuManager->Update\(\);)");
	std::regex guarded(
		R"(if \(m_menuManager\)[\s]*m_menuManager->Update\(\);)");

	std::size_t total = count_matches(src, any_call);
	std::size_t safe = count_matches(src, guarded);

	check(total > 0,
	      "Initialize() must still call m_menuManager->Update(); the invariant cannot be satisfied by deleting the call");

	if (total != safe) {
		std::fprintf(
			stderr,
			"FAIL: %zu of %zu m_menuManager->Update() call(s) lack an if (m_menuManager) guard\n",
			total - safe, total);
		++failures;
	}
}

// --- CORE-777: ~SEWidgetManager must not drain the Qt event
// queue while tearing down its dock widgets.
//
// The destructor used to call QApplication::sendPostedEvents() between
// QMainWindow::removeDockWidget() and delete. That dispatches any
// DeferredDelete already posted for the very widget about to be deleted,
// so the delete lands on an already-destructed object and Qt aborts in
// _purecall -- ~QObject deletes its QObjectData through a pure virtual
// destructor, and on the second pass the vtable has degraded to
// QObjectData, whose slot holds _purecall.
//
// Draining is unnecessary: ~QObject discards events posted to the object
// being destroyed.
static std::string strip_line_comments(const std::string &src)
{
	std::string out;
	out.reserve(src.size());

	for (std::size_t i = 0; i < src.size();) {
		if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '/') {
			while (i < src.size() && src[i] != '\n')
				++i;
		} else {
			out.push_back(src[i]);
			++i;
		}
	}

	return out;
}

static void check_widget_manager_dtor_does_not_drain_events()
{
	auto src = slurp("streamelements/SEWidgetManager.cpp");

	// Isolate the destructor body: from its signature to the first
	// closing brace in column 0. Scanning the whole file would trip over
	// the deliberate drains in PushCentralWidget() and friends.
	const std::string sig =
		"SEWidgetManager::~SEWidgetManager()";

	auto start = src.find(sig);
	check(start != std::string::npos,
	      "CORE-777: ~SEWidgetManager() not found -- update this invariant");
	if (start == std::string::npos)
		return;

	auto end = src.find("\n}", start);
	check(end != std::string::npos,
	      "CORE-777: could not find the end of ~SEWidgetManager()");
	if (end == std::string::npos)
		return;

	std::string body = src.substr(start, end - start);

	// Comments are stripped first: the fix leaves a comment naming the
	// call it must not make, and that must not satisfy the check either
	// way round.
	std::string code = strip_line_comments(body);

	check(code.find("sendPostedEvents") == std::string::npos,
	      "CORE-777: ~SEWidgetManager() must not call QApplication::sendPostedEvents() -- it turns a pending deleteLater() into a double delete");

	// And the widget must be reached through a QPointer, so a dock
	// destroyed behind our back reads back as null rather than dangling.
	check(code.find("QPointer<QDockWidget>") != std::string::npos,
	      "CORE-777: ~SEWidgetManager() must hold each dock widget in a QPointer before deleting it");
}

// --- CORE-786: the widget maps must hold QPointer, not raw pointers.
//
// Docks are children of the OBS main window (addDockWidget), and browser
// widgets are children of their dock. Qt owns both and destroys them with
// their parent -- which, on the OBSInit re-entrancy path, happens before
// ~SEWidgetManager runs. Raw pointers in these maps went stale
// and were then deleted a second time.
//
// Guarding at the point of use is not enough and was the gap in the first
// version of this fix: a QPointer constructed from an already-dangling raw
// pointer is born non-null. The map itself has to hold the QPointer.
static void check_widget_maps_hold_qpointer()
{
	auto wm = strip_line_comments(
		slurp("streamelements/SEWidgetManager.hpp"));

	check(wm.find("std::map<std::string, QPointer<QDockWidget>>") !=
		      std::string::npos,
	      "CORE-786: m_dockWidgets must be std::map<std::string, QPointer<QDockWidget>>");
	check(wm.find("std::map<std::string, QDockWidget*>") ==
		      std::string::npos,
	      "CORE-786: m_dockWidgets must not hold raw QDockWidget*");

	auto bwm = strip_line_comments(
		slurp("streamelements/SEBrowserWidgetManager.hpp"));

	check(bwm.find("QPointer<SEBrowserWidget>>") !=
		      std::string::npos,
	      "CORE-786: m_browserWidgets must hold QPointer<SEBrowserWidget>");
	check(bwm.find("std::map<std::string, SEBrowserWidget*>") ==
		      std::string::npos,
	      "CORE-786: m_browserWidgets must not hold raw SEBrowserWidget*");

	// The composition view widgets are hand-deleted, so they must be
	// QPointer too or the delete can run twice.
	auto bw = strip_line_comments(
		slurp("streamelements/SEBrowserWidget.hpp"));

	check(bw.find("QPointer<QWidget> m_activeVideoCompositionViewWidgetContainer") !=
		      std::string::npos,
	      "CORE-786: m_activeVideoCompositionViewWidgetContainer must be a QPointer");
	check(bw.find("QPointer<SEVideoCompositionViewWidget>") !=
		      std::string::npos,
	      "CORE-786: m_activeVideoCompositionViewWidget must be a QPointer");
}

// --- CORE-786: every event pump must go through SEDrainEventQueue().
//
// One choke point for every event pump the plug-in runs. A bare
// QApplication::sendPostedEvents() is how OBS's modal update dialog and its
// queued close() get dispatched from inside our own Initialize().
//
// IsObsInitFinished() distinguishes OBS's own event loop from a nested one by
// counting the pumps we run ourselves. A bare QApplication::sendPostedEvents()
// anywhere in the plugin is invisible to that counter, so the gate could open
// while OBSInit() is still on the stack -- which is the exact condition that
// corrupts the widget tree. The wrapper in SEUtils.cpp is the only
// legitimate caller.
static void check_event_pumps_are_counted()
{
	static const char *const kSources[] = {
		"streamelements/SEBrowserWidgetManager.cpp",
		"streamelements/SEMain.cpp",
		"streamelements/SENativeObsUIControlsManager.cpp",
		"streamelements/SEWidgetManager.cpp",
		"streamelements/SEWorkerManager.cpp",
		"streamelements/SEReportIssueDialog.cpp",
	};

	for (const char *const relpath : kSources) {
		auto code = strip_line_comments(slurp(relpath));

		if (code.find("sendPostedEvents") != std::string::npos) {
			std::fprintf(
				stderr,
				"FAIL: CORE-786: %s calls sendPostedEvents() directly; use SEDrainEventQueue() so the pump is counted\n",
				relpath);
			++failures;
		}
	}

	// And the wrapper itself must still contain exactly one real pump.
	auto utils = strip_line_comments(
		slurp("streamelements/SEUtils/SELifecycleUtils.cpp"));

	std::regex pump(R"(QApplication::sendPostedEvents\(\);)");

	check(count_matches(utils, pump) == 1,
	      "CORE-786: SEUtils.cpp must contain exactly one QApplication::sendPostedEvents(), inside SEDrainEventQueue()");

	check(utils.find("void SEDrainEventQueue()") != std::string::npos,
	      "CORE-786: SEDrainEventQueue() must exist in SEUtils.cpp");

	// The pump must stop once the close has been caught: every further
	// dispatch feeds events into a world that is being torn down.
	auto pump_at = utils.find("void SEDrainEventQueue()");
	auto pump_end = utils.find("\n}", pump_at);
	auto pump_body = utils.substr(pump_at, pump_end - pump_at);

	check(pump_body.find("SEIsEventPumpAllowed()") != std::string::npos,
	      "CORE-786: SEDrainEventQueue() must gate on SEIsEventPumpAllowed()");
}

// --- CORE-786: dock widgets must not be deleted unguarded.
static void check_dock_deletion_is_gated()
{
	// Every dock teardown site must go through the shared helper.
	static const char *const kSources[] = {
		"streamelements/SEWidgetManager.cpp",
		"streamelements/SEWorkerManager.cpp",
	};

	for (const char *const relpath : kSources) {
		auto s = strip_line_comments(slurp(relpath));

		if (s.find("SEDeleteDockWidgetWhenSafe") == std::string::npos) {
			std::fprintf(
				stderr,
				"FAIL: CORE-786: %s must destroy dock widgets through SEDeleteDockWidgetWhenSafe()\n",
				relpath);
			++failures;
		}
	}

	//
	// The deleter has its own domain now: naming QPointer<QDockWidget> in
	// a declaration put Qt into every includer of SELifecycleUtils.hpp,
	// which is the one header a translation unit reads to ask whether the
	// world is up yet.
	//
	auto utils = strip_line_comments(
		slurp("streamelements/SEUtils/SEDockUtils.cpp"));

	check(utils.find("SEIsUiTeardownSafe()") != std::string::npos,
	      "CORE-786: SEDeleteDockWidgetWhenSafe() must gate on SEIsUiTeardownSafe()");

	auto code = strip_line_comments(
		slurp("streamelements/SEWidgetManager.cpp"));

	// The two raw deletion forms are legitimate inside the helper and
	// nowhere else, so cut the helper out before looking for them.
	check(code.find("delete dock.data();") == std::string::npos,
	      "CORE-786: bare `delete dock.data();` outside SafeDeleteDockWidget()");
	check(code.find("dock->deleteLater();") == std::string::npos,
	      "CORE-786: bare `dock->deleteLater();` outside SafeDeleteDockWidget()");
}

// --- CORE-786: the plug-in must watch the OBS main window for close.
//
// OBSBasic::OBSInit() starts AutoUpdateThread before it emits
// FINISHED_LOADING, and that thread ends with a queued close() on the main
// window. If the close lands before Initialize() finishes, our object graph is
// half-built and must not be torn down. QEvent::Close on the main window is
// the signal; it is delivered before OBSBasic::closeEvent(), which is what
// fires EXIT.
static void check_obs_close_is_watched()
{
	auto code = strip_line_comments(
		slurp("obs-streamelements-core-plugin.cpp"));

	check(code.find("QEvent::Close") != std::string::npos,
	      "CORE-786: the plug-in must watch for QEvent::Close on the OBS main window");

	check(code.find("installEventFilter") != std::string::npos,
	      "CORE-786: the close watcher must be installed as an event filter");

	check(code.find("bool SEIsUiTeardownSafe()") != std::string::npos,
	      "CORE-786: SEIsUiTeardownSafe() must be defined in the plug-in entry point");

	check(code.find("SENoteInitializeCompleted()") != std::string::npos,
	      "CORE-786: SENoteInitializeCompleted() must be defined in the plug-in entry point");

	// Pumping the event queue anywhere under Initialize() is what nests
	// OBS's EXIT dispatch inside its FINISHED_LOADING dispatch, so the
	// whole call has to run with pumping disabled.
	check(code.find("bool SEIsEventPumpAllowed()") != std::string::npos,
	      "CORE-786: SEIsEventPumpAllowed() must be defined in the plug-in entry point");

	check(code.find("s_initializeInProgress") != std::string::npos,
	      "CORE-786: an in-progress flag must cover the whole of Initialize()");

	check(code.find("StreamElementsInitializeScope initializeScope;") !=
		      std::string::npos,
	      "CORE-786: Initialize() must be called inside StreamElementsInitializeScope");

	// The gate has to actually be consulted on the teardown path, and the
	// unsafe branch must leak rather than destroy.
	//
	// This was SEMain::Leak(), a static that could only exist while the
	// root was a singleton. The leak is now what it always was underneath
	// -- a heap-allocated reference nobody frees -- written where its
	// reason is documented (CORE-757).
	check(code.find("new std::shared_ptr<SEMain>(") != std::string::npos,
	      "CORE-786: the EXIT path must leak rather than tear down when teardown is unsafe");

	// Removing our callback mutates the vector OBSStudioAPI::on_event() is
	// iterating. Harmless normally, fatal when EXIT is dispatched from
	// inside another on_event(), so it must be gated.
	auto rm = code.find("obs_frontend_remove_event_callback(");
	check(rm != std::string::npos,
	      "CORE-786: EXIT-path callback removal not found -- update this invariant");
	if (rm != std::string::npos) {
		auto before = code.rfind("SEIsUiTeardownSafe()", rm);
		check(before != std::string::npos && rm - before < 200,
		      "CORE-786: obs_frontend_remove_event_callback() must be gated on SEIsUiTeardownSafe()");
	}

	// The filter must never swallow the event -- OBS has to close exactly
	// as it would without us.
	check(code.find("return QObject::eventFilter(watched, event);") !=
		      std::string::npos,
	      "CORE-786: the close watcher must not consume events");

	// And Initialize() must record completion, or the gate never opens.
	auto gsm = strip_line_comments(slurp("streamelements/SEMain.cpp"));

	check(gsm.find("SENoteInitializeCompleted();") != std::string::npos,
	      "CORE-786: Initialize() must call SENoteInitializeCompleted() on completion");
}

// --- CORE-860: both of sentry's crash entry points must be ours.
//
// sentry_init() installs a top-level SEH filter AND a signal(SIGABRT, ...)
// handler. Owning only the first sent every abort() -- every _purecall, so the
// whole double-destruction family -- straight to Sentry with no consent prompt,
// no module-of-interest gate and no payload.
static void check_both_sentry_doors_are_owned()
{
	auto code = strip_line_comments(
		slurp("streamelements/SESentryCrashHandler.cpp"));

	check(code.find("SetUnhandledExceptionFilter(SentryExceptionFilter)") !=
		      std::string::npos,
	      "CORE-860: the SEH filter must still be installed");

	check(code.find("signal(SIGABRT,") != std::string::npos,
	      "CORE-860: the SIGABRT door must be taken too, or abort() bypasses the gate and the consent prompt");

	check(code.find("_set_purecall_handler(") != std::string::npos,
	      "CORE-860: a pure virtual call must be identified as such, not arrive as an anonymous abort");

	// Both doors must funnel into the same path, or the gate and the
	// consent prompt exist on only one of them.
	check(count_matches(code, std::regex("HandleFatalException\\(")) >= 3,
	      "CORE-860: both entry points must call the shared HandleFatalException()");

	// The SEH path takes its CONTEXT from the OS at the fault point; the
	// abort path captures its own, from inside our handler. Only the latter
	// may drop leading frames -- see check_abort_path_drops_own_frames.
	check(code.find("HandleFatalException(pExceptionInfo, false)") !=
		      std::string::npos,
	      "CORE-860: the SEH path must NOT skip leading frames");

	check(code.find("HandleFatalException(&pointers, true)") !=
		      std::string::npos,
	      "CORE-860: the abort path MUST skip its own leading frames");

	// Identity has to survive a future bypass of the crash path.
	check(code.find("ArmStableSentryTags();") != std::string::npos,
	      "CORE-860: the stable identity tags must be armed at init, not only on the crash path");
}

// --- CORE-860: the abort path must not rubber-stamp the gate.
//
// The SIGABRT handler captures its own CONTEXT, so this plug-in is on the stack
// of every abort in the process. Without dropping those leading frames, the
// module-of-interest verdict is true for everyone's crashes.
static void check_abort_path_drops_own_frames()
{
	auto hpp = strip_line_comments(
		slurp("streamelements/SECrashContext.hpp"));

	check(hpp.find("bool skipOwnLeadingFrames") != std::string::npos,
	      "CORE-860: WalkStack() must offer the leading-frame skip");

	auto cpp = strip_line_comments(
		slurp("streamelements/SECrashContext.cpp"));

	check(cpp.find("SetSkipLeadingOwnFrames(skipOwnLeadingFrames)") !=
		      std::string::npos,
	      "CORE-860: WalkStack() must pass the skip flag through to the walker");

	// The skip must run before the frame is recorded and before the verdict
	// is taken, and must stop at the first frame that is not ours.
	auto skip = cpp.find("if (m_skippingOwnFrames) {");
	check(skip != std::string::npos,
	      "CORE-860: the walker must implement the leading-frame skip");

	if (skip != std::string::npos) {
		auto verdict = cpp.find("hasMatchModuleOfInterest =", skip);
		check(verdict != std::string::npos && verdict > skip,
		      "CORE-860: the skip must be applied before the module-of-interest verdict");

		// Both branches of the armed skip must disengage -- the one that
		// matches the abort door and the ownership-only fallback -- and
		// both before the verdict. Counted rather than measured as a byte
		// distance: the region legitimately grew a branch for SELIVE-230,
		// and a window would have to be re-guessed every time it changes.
		auto stops = cpp.find("m_skippingOwnFrames = false;", skip);
		check(stops != std::string::npos && stops < verdict,
		      "CORE-860: skipping must stop before the module-of-interest verdict is taken");

		size_t disengages = 0;
		for (auto at = cpp.find("m_skippingOwnFrames = false;", skip);
		     at != std::string::npos && at < verdict;
		     at = cpp.find("m_skippingOwnFrames = false;", at + 1))
			++disengages;

		check(disengages == 2,
		      "CORE-860/SELIVE-230: each branch of the armed skip -- door-matching and the ownership-only fallback -- must disengage at the first frame it does not recognise; a branch that never disengages would consume the whole stack and decline every crash");
	}
	std::string gateFlatEarly;
	for (size_t i = 0; i < cpp.size(); ++i)
		if (!std::isspace(static_cast<unsigned char>(cpp[i])))
			gateFlatEarly += cpp[i];

	//
	// SELIVE-230: ownership alone cannot find the leading run.
	//
	// On the purecall door the innermost frames are the CRT's -- `raise`,
	// then `abort` -- so a skip defined as "while the frame is ours"
	// disengages on frame 0 having skipped nothing, and the verdict then
	// latches on SentryPurecallHandler two frames down. The door is matched
	// by function entry instead.
	//
	check(cpp.find("SEIsCrashPlumbingFrame(pc") != std::string::npos,
	      "SELIVE-230: the armed skip must recognise the abort door's own functions; ownership alone disengages on `raise` having skipped nothing, and the gate then claims every abort in the process");

	// Present is not enough: the branch has to be REACHABLE. Pinning only
	// the call let `if (m_plumbing && m_plumbingCount)` become `if (false)`
	// with the call sitting dead inside it, and the check stayed green --
	// found by mutation while writing this, not by reading it.
	check(gateFlatEarly.find("if(m_plumbing&&m_plumbingCount){") !=
		      std::string::npos,
	      "SELIVE-230: the door-matching branch must be taken whenever a door is supplied; a branch guarded on anything else leaves the call in place and the rule inert");

	const std::string &gateFlat = gateFlatEarly;

	// And it must be the door ALONE. Our handler frames are door functions
	// already, so or-ing ownership back in buys nothing and loses
	// something: a genuine fault of ours sitting directly below _purecall
	// would be skipped with the door, and we would silently stop reporting
	// our own crashes. This is exactly the shape a later tidy-up collapses
	// into one condition, which is why it is pinned.
	check(gateFlat.find(
		      "IsModuleOfInterest(module)||SEIsCrashPlumbingFrame") ==
			      std::string::npos &&
		      gateFlat.find(
			      "SEIsCrashPlumbingFrame(pc,m_plumbing,m_plumbingCount)||IsModuleOfInterest") ==
			      std::string::npos,
	      "SELIVE-230: the armed skip must match the door ALONE when one is supplied; or-ing ownership back in swallows a genuine fault of ours directly below _purecall, which is silent under-reporting and worse than the over-reporting it cures");

	// The handler must actually supply the door, and only on the abort
	// path: an SEH CONTEXT is taken by the OS at the fault point, where we
	// are not on the stack at all, and must be judged as it stands.
	auto handlerSrc = strip_line_comments(
		slurp("streamelements/SESentryCrashHandler.cpp"));

	std::string handlerFlat;
	for (size_t i = 0; i < handlerSrc.size(); ++i)
		if (!std::isspace(static_cast<unsigned char>(handlerSrc[i])))
			handlerFlat += handlerSrc[i];

	const size_t supplies =
		handlerFlat.find("s_crashContext->SetCrashPlumbingFunctions(");

	check(supplies != std::string::npos,
	      "SELIVE-230: the handler must hand the door to the crash context before the walk, or the gate falls back to the ownership-only rule and nothing changes");

	if (supplies != std::string::npos) {
		const size_t from = supplies > 200 ? supplies - 200 : 0;

		check(handlerFlat.find("if(fromAbortDoor)", from) < supplies,
		      "SELIVE-230: the door must be supplied only on the abort path; an SEH crash's CONTEXT comes from the OS at the fault point and must not have frames skipped");
	}

	// One list, so the gate and the context advance can never disagree
	// about what the door is.
	check(handlerFlat.find("CrashPlumbingFunctions(&plumbingCount)") !=
		      std::string::npos,
	      "SELIVE-230: the gate must take the door from the same CrashPlumbingFunctions() the context advance uses");

	const auto walk = cpp.find("void SECrashContext::WalkStack(");
	check(walk != std::string::npos &&
		      cpp.find("#ifdef SE_CRASH_CONTEXT_NATIVE_WALK", walk) <
			      cpp.find("->Walk(static_cast<const CONTEXT *>",
				       walk) &&
		      cpp.find("->Walk(static_cast<const CONTEXT *>", walk) <
			      cpp.find("#elif defined(WIN32)", walk) &&
		      cpp.find("#elif defined(WIN32)", walk) <
			      cpp.find("->ShowCallstack(", walk) &&
		      cpp.find("->ShowCallstack(", walk) != std::string::npos,
	      "SELIVE-24/2N2: Win64 Sentry must not enter the DbgHelp walker");
	const auto firstCrash = handlerFlat.find(
		"if(InterlockedIncrement(&s_insideExceptionFilter)==1L){");
	check(handlerFlat.find(
		      "s_werRegistration.seHandlerStackPointer=boundary;") <
			      firstCrash &&
		      firstCrash <
			      handlerFlat.find("s_crashContext->WalkStack(") &&
		      handlerFlat.find("s_crashContext->WalkStack(") !=
			      std::string::npos,
	      "SELIVE-24/2N2: only the first crash may walk, after arming WER");
}

// Defined further down, with the scene-signal checks that first needed it.
static std::string function_body(const std::string &src,
				 const std::string &marker);

// --- CORE-2267: sentry must be handed the fault, not our handler.
//
// The abort door captures its CONTEXT inside SentryAbortHandler, so without
// a correction every event it produces is titled after our own plumbing.
// WalkStack() gets skipOwnLeadingFrames; the event must get the equivalent.
//
// Two halves matter and both are pinned: sentry gets the advanced context,
// and OBS's own filter does NOT -- its crash log should describe the process
// as the OS saw it.
static void check_sentry_is_handed_the_fault_not_our_handler()
{
	auto cpp = strip_line_comments(
		slurp("streamelements/SESentryCrashHandler.cpp"));

	std::string flat;
	for (size_t i = 0; i < cpp.size(); ++i)
		if (!std::isspace(static_cast<unsigned char>(cpp[i])))
			flat += cpp[i];

	check(flat.find("s_sentryExceptionFilter(&sentryPointers)") !=
		      std::string::npos,
	      "CORE-2267: sentry's filter must receive the corrected pointers, or every abort-door event is titled after our own handler frames");

	check(flat.find("s_hostExceptionFilter(pExceptionInfo)") !=
		      std::string::npos,
	      "CORE-2267: OBS's own filter must keep the ORIGINAL pointers; its crash log should describe the process as the OS saw it");

	check(flat.find("if(fromAbortDoor){") != std::string::npos,
	      "CORE-2267: the correction must be gated on the abort door; an SEH CONTEXT comes from the OS at the fault point and must not be advanced");

	// The door list IS the definition of the correction, and it stayed with
	// the handler when the walk moved out to its own translation unit. A
	// leg dropped from here is a whole class of event quietly going back to
	// being titled after our own frames, with nothing else failing.
	check(flat.find("(constvoid*)&SentryAbortHandler") != std::string::npos,
	      "CORE-2267: the plumbing list must still name SentryAbortHandler, or the abort door's innermost frame is never skipped");

	check(flat.find("(constvoid*)&SentryPurecallHandler") !=
		      std::string::npos,
	      "CORE-2267: the plumbing list must still name SentryPurecallHandler, or every purecall event is titled after it");

	check(flat.find("(constvoid*)&abort") != std::string::npos,
	      "CORE-2267: the plumbing list must still name abort");

	check(flat.find("(constvoid*)&raise") != std::string::npos,
	      "CORE-2267: the plumbing list must still name raise");

	check(flat.find("(constvoid*)&_purecall") != std::string::npos,
	      "CORE-2267: the plumbing list must still name _purecall");

	// The walk itself. A translation unit of its own since the follow-up,
	// depending on windows.h and nothing else, so that tests/ can compile
	// it and drive the real RtlVirtualUnwind over a real stack.
	auto walk = strip_line_comments(
		slurp("streamelements/SECrashPlumbingUnwind.cpp"));

	std::string walkFlat;
	for (size_t i = 0; i < walk.size(); ++i)
		if (!std::isspace(static_cast<unsigned char>(walk[i])))
			walkFlat += walk[i];

	// Fail-safe: the fallback is the whole safety argument.
	auto body = function_body(
		walk, "bool AdvanceContextPastPlumbingImpl(CONTEXT *context,");

	check(!body.empty(),
	      "CORE-2267: the context-advance implementation must be present");

	std::string fb;
	for (size_t i = 0; i < body.size(); ++i)
		if (!std::isspace(static_cast<unsigned char>(body[i])))
			fb += body[i];

	check(fb.find("work.Rsp<=lastSp") != std::string::npos,
	      "CORE-2267: the walk must abandon when the stack pointer fails to strictly increase -- that is the tell that an unwind has lost the stack");

	check(fb.find("if(!entry)returnfalse;") != std::string::npos,
	      "CORE-2267: a frame with no RUNTIME_FUNCTION must abandon the walk rather than be guessed past");

	check(fb.find("IsPlumbingFrame(work.Rip,plumbing,plumbingCount)||work.Rip==context->Rip") !=
		      std::string::npos,
	      "CORE-2267: a walk that never escapes the listed functions, or that moves nothing, must keep the original context");

	check(walkFlat.find(
		      "__except(EXCEPTION_EXECUTE_HANDLER){returnfalse;}") !=
		      std::string::npos,
	      "CORE-2267: the walk runs on a stack that may be why the process is dying, so it must be guarded and fall back on a fault");
}

// --- A queued task must not call a virtual on a destroyed widget.
//
// SEPleaseWaitWindow is dual-owned -- Qt through the parent, the services
// bundle through a shared_ptr -- and Create() guards its deleter with a
// QPointer because either can get there first. Show() and Hide() posted
// lambdas capturing a raw `this`, and both open() and hide() reach the
// virtual QWidget::setVisible. A queued call landing after destruction
// dispatches through a rewound vtable and reaches _purecall -> abort, which
// is the SELIVE-3J shape and a contributor to the 1,668-event purecall
// family.
static void check_queued_window_tasks_do_not_capture_a_raw_this()
{
	auto cpp = strip_line_comments(
		slurp("streamelements/SEPleaseWaitWindow.cpp"));

	std::string flat;
	for (size_t i = 0; i < cpp.size(); ++i)
		if (!std::isspace(static_cast<unsigned char>(cpp[i])))
			flat += cpp[i];

	check(flat.find("QtPostTask([this]") == std::string::npos,
	      "SEPleaseWaitWindow must not post a task capturing a raw `this`: it is dual-owned, so Qt can destroy it before the task runs, and open()/hide() then dispatch QWidget::setVisible through a rewound vtable into _purecall");

	// Non-vacuous: the posts must still exist, and must be guarded.
	check(flat.find("QPointer<SEPleaseWaitWindow>self(this);") !=
		      std::string::npos,
	      "SEPleaseWaitWindow::Show/Hide must take a QPointer before posting; Qt zeroes it on destruction, which is what makes the queued task safe");

	check(flat.find("QtPostTask([self]") != std::string::npos,
	      "the posted task must capture the tracked handle by value");

	check(flat.find("if(self)self->open();") != std::string::npos &&
		      flat.find("if(self)self->hide();") != std::string::npos,
	      "both posted tasks must test the handle before dereferencing it; capturing a QPointer and then using it unconditionally fixes nothing");

	// The same hazard, one level up, and reached the other way round.
	//
	// SEWidgetManager connects two lambdas to every dock's signals with the
	// THREE-argument QObject::connect, so the connection's lifetime follows
	// the DOCK -- there is no context object, because the manager is not a
	// QObject. ~SEWidgetManager then calls removeDockWidget() and hide(),
	// which emit SYNCHRONOUSLY, from the BASE destructor: the derived part
	// is gone and the vtable is demoted to one where
	// SerializeDockingWidgets() is pure virtual, which is exactly what the
	// PersistState() those handlers schedule ends up calling through
	// SEStatePersistence's borrowed raw pointer. SELIVE-215.
	auto manager = strip_line_comments(
		slurp("streamelements/SEWidgetManager.cpp"));

	std::string managerFlat;
	for (size_t i = 0; i < manager.size(); ++i)
		if (!std::isspace(static_cast<unsigned char>(manager[i])))
			managerFlat += manager[i];

	check(managerFlat.find("&QDockWidget::visibilityChanged,[this]()") ==
		      std::string::npos,
	      "SEWidgetManager must not connect a dock's visibilityChanged to a lambda capturing a bare `this`: the connection belongs to the dock, and ~SEWidgetManager emits it from the base destructor");

	check(managerFlat.find("[savedId,dock,this](Qt::DockWidgetArea") ==
		      std::string::npos,
	      "SEWidgetManager must not connect a dock's dockLocationChanged to a lambda capturing a bare `this`, for the same reason");

	// Non-vacuous: the guard must exist and must be tested.
	check(managerFlat.find("std::weak_ptr<bool>alive=m_alive;") !=
		      std::string::npos,
	      "the dock handlers must take a weak liveness token before being connected");

	// BOTH handlers, counted rather than merely present: a guard removed
	// from one of the two is exactly the mutation a "does it appear"
	// check waves through, and that is how this one was found.
	size_t guards = 0;
	for (size_t at = managerFlat.find("if(!live||!*live)return;");
	     at != std::string::npos;
	     at = managerFlat.find("if(!live||!*live)return;", at + 1))
		++guards;

	check(guards == 2,
	      "both dock handlers must test the token before touching the manager; capturing it and then using `this` unconditionally fixes nothing, and guarding only one of the two leaves the other reachable");

	check(slurp("streamelements/SEWidgetManager.hpp")
			      .find("std::shared_ptr<bool> m_alive") !=
		      std::string::npos,
	      "SEWidgetManager must own the liveness token its dock handlers hold weakly");

	// And the destructor must disarm BEFORE it touches a dock, because
	// removeDockWidget() and hide() both emit synchronously.
	auto destructor =
		function_body(manager, "SEWidgetManager::~SEWidgetManager()");

	check(!destructor.empty(),
	      "SELIVE-215: the widget manager's destructor must be present");

	std::string destructorFlat;
	for (size_t i = 0; i < destructor.size(); ++i)
		if (!std::isspace(static_cast<unsigned char>(destructor[i])))
			destructorFlat += destructor[i];

	const size_t disarm = destructorFlat.find("*m_alive=false;");
	const size_t removes = destructorFlat.find("removeDockWidget(dock)");

	check(disarm != std::string::npos,
	      "~SEWidgetManager must disarm its dock handlers");

	check(removes != std::string::npos,
	      "non-vacuity: the destructor must still remove its docks, or the ordering below is comparing against nothing");

	check(disarm < removes,
	      "~SEWidgetManager must disarm BEFORE it removes or hides a dock: both emit synchronously, so a disarm placed after them runs too late to stop the handler it exists to stop");

	check(destructorFlat.find(
		      "QObject::disconnect(dock,nullptr,nullptr,nullptr);") !=
		      std::string::npos,
	      "~SEWidgetManager must sever each dock's signals before removing it");
}

// --- CORE-2267 / CORE-967: the abort door must not report one death twice.
//
// HandleFatalException() never returns on the first pass -- every path through
// its outermost branch ends in TerminateProcess(). So the code after it in
// SentryAbortHandler() runs only on RE-ENTRY, which the crash path provokes
// routinely: the consent prompt and OBS's own MessageBoxA both pump a modal
// message loop, Qt timers keep firing on a half-destroyed process, and a
// second pure virtual call aborts inside the first crash.
//
// Handing that to sentry's displaced handler unconditionally emitted a second
// event for the same death -- one that skipped the module-of-interest gate and
// the consent prompt, because both live in HandleFatalException(). It produced
// 2,044 events across 1,275 machines, titled "handle_sigabrt" after sentry's
// own handler frame rather than after anything that broke.
//
// The chain is kept for the case it was written for -- our own path returning
// instead of terminating, which would be a bug in it -- and conditioned on the
// depth being back to zero, which is the only way to tell the two apart.
static void check_the_abort_door_does_not_report_a_reentry()
{
	auto cpp = strip_line_comments(
		slurp("streamelements/SESentryCrashHandler.cpp"));

	// The file forward-declares this as well as defining it, so anchor on
	// the LAST occurrence -- the definition. Anchoring on the first picks up
	// the declaration and then walks into the next function's body.
	const std::string marker =
		"void __cdecl SentryAbortHandler(int signum)";
	const auto defPos = cpp.rfind(marker);

	check(defPos != std::string::npos,
	      "CORE-2267: SentryAbortHandler() must be present to be checked");

	auto body = defPos == std::string::npos
			    ? std::string()
			    : function_body(cpp.substr(defPos), marker);

	check(!body.empty(),
	      "CORE-2267: SentryAbortHandler() must be present to be checked");

	std::string flat;
	for (size_t i = 0; i < body.size(); ++i)
		if (!std::isspace(static_cast<unsigned char>(body[i])))
			flat += body[i];

	check(flat.find("HandleFatalException(&pointers,true)") !=
		      std::string::npos,
	      "CORE-2267: the abort door must route through HandleFatalException(), which is where the module gate and the consent prompt live");

	// The rule.
	check(flat.find(
		      "InterlockedCompareExchange(&s_insideExceptionFilter,0L,0L)==0L&&s_sentryAbortHandler") !=
		      std::string::npos,
	      "CORE-2267: the hand-back to sentry's displaced SIGABRT handler must be conditioned on s_insideExceptionFilter being back to 0; an unconditional chain reports every re-entrant abort a second time, bypassing both the module-of-interest gate and the consent prompt");

	// And the shape it must never go back to.
	check(flat.find("true);if(s_sentryAbortHandler)") == std::string::npos,
	      "CORE-2267: the hand-back must not sit directly on HandleFatalException() returning -- that is the unconditional form, and returning is exactly what a re-entrant abort does");

	check(flat.find("TerminateProcess(GetCurrentProcess(),3)") !=
		      std::string::npos,
	      "CORE-967: the abort door must terminate; abort() returning to its caller is undefined behaviour");
}

// --- CORE-861: a failing sentry_init() must say why, and must not depend on
// the process working directory.
//
// Every way sentry_init() can fail logs through SENTRY_WARN, which is compiled
// in but discarded unless options->debug is set. Without the logger installed,
// an install with no crash reporting at all produced one line -- "sentry_init()
// failed" -- and no way to find out why.
//
// Separately, obs_module_config_path() is relative on a portable install, and a
// relative path handed to sentry is resolved against the process working
// directory, which no plug-in controls.
static void check_sentry_init_is_diagnosable()
{
	auto code = strip_line_comments(
		slurp("streamelements/SESentryCrashHandler.cpp"));

	check(code.find("sentry_options_set_logger(") != std::string::npos,
	      "CORE-861: sentry's own diagnostics must be routed into the OBS log");

	// The logger is inert unless debug is enabled -- that is the whole
	// reason the failures were invisible.
	check(code.find("sentry_options_set_debug(options, 1)") !=
		      std::string::npos,
	      "CORE-861: sentry debug must be on, or the logger above is never called");

	// ...but the default level must stay above DEBUG, or every start-up
	// writes a wall of SDK chatter into the user's log.
	check(code.find("sentry_options_set_logger_level(") !=
		      std::string::npos,
	      "CORE-861: the logger level must be set, or the default DEBUG stream floods the log");

	check(code.find("SENTRY_LEVEL_WARNING") != std::string::npos,
	      "CORE-861: the default logger level must be WARNING so failures still explain themselves");

	// The database path must not be left relative.
	//
	// Anchored on the call expression, not on the name: the function's own
	// definition contains the name too, so a bare find() still matches
	// after the call site is removed and proves nothing.
	std::regex resolvesConfigPath(
		R"(ResolveAgainstHostExecutable\(\s*utf8_to_wstring\(databasePath\)\s*\))");
	check(count_matches(code, resolvesConfigPath) == 1,
	      "CORE-861: the config path handed to sentry must go through ResolveAgainstHostExecutable()");

	// The resolved value, not the raw one, is what sentry must receive.
	std::regex setsResolved(
		R"(sentry_options_set_database_pathw\(\s*options,\s*resolved\.c_str\(\))");
	check(count_matches(code, setsResolved) == 1,
	      "CORE-861: sentry_options_set_database_pathw() must be given the resolved path");

	// And the MAX_PATH ceiling must be reported rather than left as a silent
	// absence of crash reports. Anchored on the emitted message, so that
	// deleting the blog() is what fails -- renaming the constant is not.
	std::regex warnsOnLimit(
		R"(blog\(LOG_WARNING[\s\S]{0,400}?MAX_PATH limit of)");
	check(count_matches(code, warnsOnLimit) >= 1,
	      "CORE-861: a database path too close to MAX_PATH must be warned about explicitly");

	check(code.find(
		      "resolved.size() + kLongestSentryChildPath >= MAX_PATH") !=
		      std::string::npos,
	      "CORE-861: the MAX_PATH check must account for the files sentry creates inside the database directory, not just the directory itself");
}

// --- CORE-862: queued Qt tasks must not run once crash reporting has begun.
//
// The consent prompt is a native Win32 modal dialog, and every Win32 modal loop
// dispatches the private message Qt's event dispatcher uses to drain its
// posted-event queue. So putting the prompt up runs whatever was queued -- and a
// task that calls QDialog::exec() blocks the crash path behind an unrelated
// modal dialog.
static void check_queued_tasks_suppressed_during_crash()
{
	auto code = strip_line_comments(
		slurp("streamelements/SEUtils/SEAsyncTaskUtils.cpp"));

	// Both queued paths -- QtPostTask's executor and QtDelayTask's timer
	// lambda -- must skip the task AND release the waiter. Dropping a task
	// without calling finish() does not remove the deadlock, it moves it
	// onto whichever thread called QtExecSync and is blocked in
	// result.wait().
	std::regex gateReleasesWaiter(
		R"(if \(IsCrashReportingInProgress\(\)\)\s*\{\s*finish\(\);\s*return;)");
	check(count_matches(code, gateReleasesWaiter) == 2,
	      "CORE-862: both queued paths must call finish() before returning, or a QtExecSync caller is left blocked forever");

	// The same-thread QtExecSync shortcut bypasses the queue entirely and
	// runs the task inline, so it needs its own gate -- and the crashing
	// thread is usually this one. Negated form, hence a separate check.
	std::regex execSyncGated(
		R"(if \(!IsCrashReportingInProgress\(\)\)\s*task\(\);)");
	check(count_matches(code, execSyncGated) == 1,
	      "CORE-862: the QtExecSync same-thread path must be gated too -- it never touches the queue");

	// A dropped task must not be reported as having run: the gate has to sit
	// above the running flag, not below it.
	auto gate = code.find("if (IsCrashReportingInProgress())");
	auto running = code.find("item->running = true;");
	check(gate != std::string::npos && running != std::string::npos &&
		      gate < running,
	      "CORE-862: the crash gate must precede item->running, or dropped tasks appear as running in async-context.json");
}

// --- CORE-863: the allocation door must be owned, chained, and not seized.
//
// BugSplat installed five process-global CRT hooks; the Sentry migration
// dropped all five and CORE-860 recovered two. This is the allocation one.
//
// The design constraint is as important as the hook itself: BugSplat's
// memory_depleted() force-crashes on any allocation failure, which would
// preempt libobs's own bmalloc -> bcrash handling. Ours observes and chains.
static void check_oom_handler_observes_and_chains()
{
	auto code = strip_line_comments(
		slurp("streamelements/SESentryCrashHandler.cpp"));

	check(code.find("_set_new_handler(SentryNewHandler)") !=
		      std::string::npos,
	      "CORE-863: the allocation door must be taken, or an OOM is reported as a generic abort at best");

	// malloc failures must route through it too -- libobs allocates through
	// bmalloc -> malloc, which is the largest allocator in the process.
	check(code.find("_set_new_mode(1)") != std::string::npos,
	      "CORE-863: _set_new_mode(1) must route malloc failures through the handler as well");

	// The displaced handler must be kept and called: an upstream handler
	// that can free memory and ask for a retry has to still win.
	check(code.find("s_previousNewHandler = _set_new_handler(") !=
		      std::string::npos,
	      "CORE-863: the displaced new handler must be captured for chaining");

	std::regex chains(
		R"(if \(s_previousNewHandler\)\s*return s_previousNewHandler\(size\);)");
	check(count_matches(code, chains) == 1,
	      "CORE-863: the handler must chain and pass the upstream answer through, not swallow a retry request");

	// And it must otherwise return 0 -- that is what preserves standard
	// semantics (bad_alloc thrown, malloc returns NULL) rather than seizing
	// the host's policy the way BugSplat's terminator() did.
	auto handler = code.find("int __cdecl SentryNewHandler(size_t size)");
	check(handler != std::string::npos,
	      "CORE-863: SentryNewHandler not found -- update this invariant");

	if (handler != std::string::npos) {
		auto body = code.substr(handler, 700);

		check(body.find("return 0;") != std::string::npos,
		      "CORE-863: the handler must return 0 when nothing upstream can help, so operator new still throws and malloc still returns NULL");

		check(body.find("terminator") == std::string::npos &&
			      body.find("TerminateProcess") ==
				      std::string::npos,
		      "CORE-863: the handler must NOT force-crash the process -- that would preempt libobs's own bmalloc failure handling");

		// The guard buffer exists for exactly this moment.
		check(body.find("ReleaseGuardBuffer();") != std::string::npos,
		      "CORE-863: the new handler must hand the guard buffer back at the moment memory ran out");
	}

	// crash.kind precedence: a sticky, inferred OOM flag must not relabel a
	// definite, proximate purecall.
	std::regex kindPrecedence(
		R"(s_abortIsPurecall\s*\?\s*"purecall"\s*:\s*s_sawOutOfMemory\s*\?\s*"oom"\s*:\s*fromAbortDoor\s*\?\s*"abort"\s*:\s*"exception")");
	check(count_matches(code, kindPrecedence) == 1,
	      "CORE-863: crash.kind must rank purecall above the sticky OOM flag, OOM above a bare abort, and distinguish the two doors");

	// And it must be set on the SHARED path, not in the abort handler.
	// An uncaught std::bad_alloc never reaches abort() on MSVC -- `throw`
	// raises a real SEH exception (0xE06D7363), so it lands in the filter.
	// Tagging only in the abort handler left the OOM this exists for
	// untagged, which a test run caught.
	auto shared = code.find(
		"static LONG HandleFatalException(PEXCEPTION_POINTERS pExceptionInfo,");
	auto tag = code.find("sentry_set_tag(\"crash.kind\", kind);");
	auto abortDoor = code.find("static void __cdecl SentryAbortHandler(");

	check(shared != std::string::npos && tag != std::string::npos &&
		      abortDoor != std::string::npos,
	      "CORE-863: crash.kind wiring not found -- update this invariant");

	if (shared != std::string::npos && tag != std::string::npos &&
	    abortDoor != std::string::npos) {
		check(tag > shared && tag < abortDoor,
		      "CORE-863: crash.kind must be set on the shared crash path, not only in the abort handler -- an uncaught bad_alloc arrives through the SEH filter");
	}
}

// --- CORE-863: the guard buffer must be released before anything allocates.
//
// It is reserved so that collection has headroom on an exhausted process. It
// used to be handed back on the first line of Collect(), which runs after the
// stack walk and after the consent prompt -- both of which allocate.
static void check_guard_buffer_released_first()
{
	auto code = strip_line_comments(
		slurp("streamelements/SESentryCrashHandler.cpp"));

	auto entry = code.find(
		"static LONG HandleFatalException(PEXCEPTION_POINTERS pExceptionInfo,");
	check(entry != std::string::npos,
	      "CORE-863: HandleFatalException not found -- update this invariant");

	if (entry == std::string::npos)
		return;

	auto release = code.find(
		"SECrashContext::ReleaseGuardBuffer();", entry);
	auto walk = code.find("WalkStack(", entry);

	check(release != std::string::npos,
	      "CORE-863: the crash path must release the guard buffer");
	check(walk != std::string::npos,
	      "CORE-863: WalkStack call not found -- update this invariant");

	if (release != std::string::npos && walk != std::string::npos) {
		check(release < walk,
		      "CORE-863: the guard buffer must be released BEFORE the stack walk, which allocates");
	}
}

// --- CORE-862: the consent prompt must be bounded.
//
// The choke point in __QtPostTask_Impl stops OUR queued work from opening a
// modal dialog inside the prompt. It cannot stop OBS's own posted calls or
// another plug-in's, and nothing can -- a nested modal loop is above us on the
// stack and no other thread can unwind it. So the prompt needs a deadline, or a
// crashed process can sit there indefinitely holding the user's machine.
static void check_consent_prompt_is_bounded()
{
	auto code = strip_line_comments(
		slurp("streamelements/SESentryCrashHandler.cpp"));

	check(code.find("CRASH_PROMPT_DEADLINE_MS") != std::string::npos,
	      "CORE-862: the consent prompt must have a deadline");

	// Armed immediately before the prompt and released immediately after --
	// scoped to the prompt alone, because everything after it is already
	// bounded and a watchdog spanning the upload would have to outlast it.
	auto arm = code.find("ArmPromptWatchdog();");
	auto prompt = code.find("SECrashConsentDialog::Prompt(");
	auto disarm = code.find("DisarmPromptWatchdog();");

	check(arm != std::string::npos && prompt != std::string::npos &&
		      disarm != std::string::npos,
	      "CORE-862: prompt watchdog wiring not found -- update this invariant");

	if (arm != std::string::npos && prompt != std::string::npos &&
	    disarm != std::string::npos) {
		check(arm < prompt,
		      "CORE-862: the watchdog must be armed BEFORE the prompt, or it cannot bound it");
		check(disarm > prompt,
		      "CORE-862: the watchdog must be released AFTER the prompt returns");
	}

	// TerminateProcess, not exit() and not abort(): both run code on the way
	// out, and abort() would re-enter our own SIGABRT handler.
	auto watchdog = code.find("PromptWatchdogThreadProc");
	check(watchdog != std::string::npos,
	      "CORE-862: watchdog thread proc not found -- update this invariant");

	if (watchdog != std::string::npos) {
		auto body = code.substr(watchdog, 900);

		check(body.find("TerminateProcess") != std::string::npos,
		      "CORE-862: the watchdog must terminate the process when the deadline passes");
		check(body.find("abort()") == std::string::npos &&
			      body.find("exit(") == std::string::npos,
		      "CORE-862: the watchdog must not use abort() or exit() -- abort() re-enters our own SIGABRT handler");
	}
}

// --- CORE-865: the encoder must be released once per OBJECT, not per consumer.
//
// AddConsumer acquires inside `if (!m_object)` -- once, for the first consumer.
// RemoveConsumer used to release unconditionally, above the guard, so N
// consumers produced one acquire and N releases. Several providers share one
// obs_encoder_t, so the second consumer to leave destroyed an encoder the
// others were still holding, and the next release wrote through freed memory.
static void check_encoder_released_once_per_object()
{
	auto code = strip_line_comments(
		slurp("streamelements/SEUtils/SELazyOBSVideoEncoderProvider.hpp"));

	auto remove = code.find("void RemoveConsumer()");
	check(remove != std::string::npos,
	      "CORE-865: RemoveConsumer not found -- update this invariant");

	if (remove == std::string::npos)
		return;

	auto body = code.substr(remove, 900);

	auto guard = body.find("if (m_refCount <= 0 && m_object)");
	auto release = body.find("ReleaseRef(m_object);");

	check(guard != std::string::npos,
	      "CORE-865: the last-consumer guard must remain");
	check(release != std::string::npos,
	      "CORE-865: RemoveConsumer must still release the encoder");

	if (guard != std::string::npos && release != std::string::npos) {
		check(release > guard,
		      "CORE-865: ReleaseRef must sit INSIDE the m_refCount <= 0 branch -- releasing once per consumer destroys an encoder other consumers still hold");
	}

	// And exactly one release site, so the guarded one cannot be joined by an
	// unguarded one later.
	check(count_matches(code, std::regex(R"(ReleaseRef\(m_object\);)")) ==
		      1,
	      "CORE-865: there must be exactly one ReleaseRef(m_object) call site");

	// The acquire stays guarded too; the whole point is that the two match.
	auto add = code.find("void AddConsumer()");
	if (add != std::string::npos) {
		auto addBody = code.substr(add, 500);
		check(addBody.find("if (!m_object)") != std::string::npos,
		      "CORE-865: AddConsumer must still acquire only for the first consumer");
	}
}

// --- CORE-864: sentry-wer.dll must never be installed next to obs64.exe.
//
// sentry_backend_native.c's wer_default_path() joins "sentry-wer.dll" onto the
// directory of the HOST EXECUTABLE and registers whatever it finds. A copy in
// bin\64bit would therefore be registered by sentry itself -- and sentry's
// module claims every fast-fail and every heap corruption in the process, OBS's
// own and every other plug-in's, with no module-of-interest gate and no consent.
//
// That is the entire CORE-860 decision, silently undone for one crash class, by
// a one-line change to a copy rule. The CMake staging directory and every
// installed plug-in directory keep it out of the host executable's folder.
static void check_sentry_wer_is_not_beside_the_host_executable()
{
	auto cmake = slurp("CMakeLists.txt");

	// Isolate the rule that copies the two WER modules, and assert about ITS
	// destinations. Searching the whole file would prove nothing: the file
	// mentions bin/<BITS>bit legitimately, for the BugSplat runtime.
	auto copyRule = cmake.find("foreach(se_wer_target");

	check(copyRule != std::string::npos,
	      "CORE-864: both WER modules must be copied beside the plug-in, or the gating module has nothing to forward to");

	if (copyRule != std::string::npos) {
		auto ruleEnd = cmake.find("endforeach()", copyRule);
		auto rule = cmake.substr(copyRule, ruleEnd - copyRule);

		check(rule.find("obs-plugins/${BITS}bit") != std::string::npos,
		      "CORE-864: the WER modules must be copied into obs-plugins/<BITS>bit, where the handler resolves them");

		// The one that matters. bin/<BITS>bit is the host executable's
		// directory, which is exactly where sentry looks.
		check(rule.find("/bin/${BITS}bit") == std::string::npos,
		      "CORE-864: the WER modules must NOT be copied into bin/<BITS>bit -- sentry would register sentry-wer.dll itself, ungated and unconsented");
	}

	auto nsi = slurp("CI/obs-streamelements-installer/main.nsi");

	auto extract = nsi.find("!macro ExtractSEModule directory");
	auto end = nsi.find("!macroend", extract);
	check(extract != std::string::npos && end != std::string::npos,
	      "CORE-864: the installer must extract the module and its WER DLLs together");
	if (extract != std::string::npos && end != std::string::npos) {
		const auto files = nsi.substr(extract, end - extract);
		std::regex output(R"(SetOutPath)");
		check(count_matches(files, output) == 1 &&
			      files.find(R"(SetOutPath "${directory}")") !=
				      std::string::npos &&
			      files.find(
				      R"(File /nonfatal "${SE_INPUT_BIN}\sentry-wer.dll")") !=
				      std::string::npos &&
			      files.find(
				      R"(File /nonfatal "${SE_INPUT_BIN}\se-crash-wer.dll")") !=
				      std::string::npos,
		      "CORE-864: both WER DLLs must share the plug-in destination, not the host executable directory");
	}
	check(nsi.find(R"(ExtractSEModule "$INSTDIR\bin\64bit")") ==
		      std::string::npos,
	      "CORE-864: sentry-wer.dll must not be installed beside obs64.exe");
}

// --- CORE-864: the WER module must gate before it forwards.
//
// It runs in WerFault.exe with no way to ask anything. If it forwarded first
// and gated afterwards there would be nothing to undo -- sentry's module hands
// the crash to the daemon, which writes and uploads it.
static void check_wer_module_gates_before_forwarding()
{
	auto code = slurp("streamelements/SEWerModule.cpp");

	// Anchored on the CALL SITES, never on the definitions. A check that
	// matched "static BOOL SEWerStackTouchesModuleOfInterest(" would still
	// pass with the call deleted, which is precisely the regression it is
	// meant to catch.
	auto walk = code.find("!SEWerStackTouchesModuleOfInterest(");
	auto forward = code.find("return SEWerForwardToSentry(");

	check(walk != std::string::npos,
	      "CORE-864: the module must walk the crashed stack");
	check(forward != std::string::npos,
	      "CORE-864: the module must forward to sentry's module");

	if (walk != std::string::npos && forward != std::string::npos) {
		check(walk < forward,
		      "CORE-864: the gate must run before the forward -- once sentry's module has the crash, it is reported");
	}

	// Ownership is sentry's verdict, never ours. Claiming a crash sentry
	// will not report suppresses WER's own handling and reports nothing.
	check(code.find("*ownershipClaimed = TRUE") == std::string::npos,
	      "CORE-864: the module must never claim ownership on its own account; it propagates whatever sentry's module decided");
}

// --- CORE-864: the prompt must disclose the reports it cannot ask about.
//
// Heap corruption and fast-fail are reported without any prior answer, because
// there is no moment at which they could ask for one. A user is entitled to
// know that, and to know how much smaller that payload is than the one this
// dialog is about. The disclosure is the only place either is said.
static void check_prompt_discloses_automatic_reports()
{
	auto dialog =
		slurp("streamelements/SECrashConsentDialog.cpp");

	// Anchored on the AddControl that DISPLAYS it, not on the string's
	// definition -- a dialog that defines the text and never shows it would
	// otherwise pass while telling the user nothing.
	check(dialog.find("ATOM_STATIC, AUTOMATIC_REPORT_TEXT") !=
		      std::string::npos,
	      "CORE-864: the consent dialog must display the automatic-report disclosure, not merely define it");

	// And the disclosure has to stay true. It promises those reports carry
	// no configuration archive and no screenshot, which holds only because
	// the WER module never collects a payload.
	auto module = slurp("streamelements/SEWerModule.cpp");

	check(module.find("Collect(") == std::string::npos,
	      "CORE-864: the WER module must not collect a payload -- the prompt tells the user these reports carry none");
}

// --- CORE-864: the registration block's prefix is sentry's, byte for byte.
//
// Our module forwards with the same context pointer, and sentry's
// read_registration() does a fixed-size read of sentry_wer_registration_t from
// it, then derives the shared-memory name it reaches the daemon over. A field
// inserted into the prefix silently stops that name matching, and nothing is
// ever reported -- with every log line still saying the module was registered.
static void check_wer_registration_prefix_is_asserted()
{
	auto header =
		slurp("streamelements/SEWerRegistration.h");

	check(header.find("static_assert(offsetof(SEWerRegistration, seMagic) == 16") !=
		      std::string::npos,
	      "CORE-864: the sentry-compatible prefix must be pinned by a static_assert, not by a comment");
	check(header.find("app_tid") != std::string::npos,
	      "CORE-864: the registration block must carry app_tid; the shared-memory name is derived from it");
}


// --- CORE-954: every value resolve.sh emits must be declared as an action output.
//
// A composite action exposes only the outputs it names. `emit foo` writes to
// GITHUB_OUTPUT of the inner step, but if action.yml has no `foo:` block then
// `steps.<id>.outputs.foo` evaluates to the empty string in the caller -- with
// no warning, no error, and a workflow log that looks correct because
// resolve.sh logs what it computed rather than what the caller received.
//
// That is not hypothetical. linear_base_tag was emitted from CORE-783 onward
// and never declared, so `base_ref` was silently empty on every Linear sync for
// months: the CLI fell back to its own scan base and each release held only its
// own build's issues -- exactly the bug CORE-783 was filed to fix. It surfaced
// only because a later step guarded on the output being non-empty and was
// skipped.
//
// This is the general form of that gate rather than a check for one key: any
// future `emit` that someone forgets to declare fails here instead.
static void check_every_emitted_output_is_declared()
{
	auto action = slurp(".github/actions/se-release/action.yml");

	// The declarations live under a top-level `outputs:` block; everything
	// after it up to the next top-level key is what the action exposes.
	auto outputs_at = action.find("\noutputs:");
	check(outputs_at != std::string::npos,
	      "CORE-954: se-release/action.yml must declare an outputs block");

	if (outputs_at == std::string::npos)
		return;

	// The block ends at the next line that starts in column 0 and is not a
	// comment -- `runs:` in practice.
	std::string outputs = action.substr(outputs_at + 1);
	std::regex next_top_level(R"(\n(?=[a-z][a-z-]*:))");
	std::smatch m;

	if (std::regex_search(outputs, m, next_top_level))
		outputs = outputs.substr(0, m.position(0));

	// Every `emit <key>` across the action's shell scripts.
	static const char *const scripts[] = {
		".github/actions/se-release/resolve.sh",
		".github/actions/se-release/prevtag.sh",
		".github/actions/se-release/publish.sh",
		".github/actions/se-release/notes.sh",
		".github/actions/se-release/changelog.sh",
		".github/actions/se-release/attach-assets.sh",
		".github/actions/se-release/dispatch.sh",
	};

	// Anchored on a line start without std::regex::multiline, which this
	// MSVC does not provide. Group 2 is the key.
	std::regex emit(R"((^|\n)[ \t]*emit[ \t]+([a-z_]+))");

	std::size_t emitted = 0;

	for (const char *script : scripts) {
		std::string src;

		try {
			src = slurp(script);
		} catch (...) {
			continue; // a script may legitimately not exist
		}

		auto begin = std::sregex_iterator(src.begin(), src.end(), emit);
		auto end = std::sregex_iterator();

		for (auto it = begin; it != end; ++it) {
			const std::string key = (*it)[2].str();

			++emitted;

			const bool declared =
				outputs.find("\n  " + key + ":") !=
				std::string::npos;

			if (!declared) {
				std::fprintf(stderr,
					     "FAIL: CORE-954: '%s' is emitted by %s but not declared in se-release/action.yml, so the caller reads an empty string\n",
					     key.c_str(), script);
				++failures;
			}
		}
	}

	check(emitted > 0,
	      "CORE-954: no emitted outputs were found at all -- the emit pattern or the script list has moved");
}

// --- CORE-954: the full release must adopt the issues of the releases it
//     overtakes BEFORE any of them are cancelled.
//
// Cancelling a release whose issues were not taken over is the failure this
// pair exists to prevent: the work shipped, but the release that delivered it
// does not list it and the one that does is Canceled.
static void check_full_release_adopts_before_cancelling()
{
	auto wf = slurp(".github/workflows/release.yml");

	// The ids are matched with their trailing newline. Without it,
	// find("id: linear_adopt") is satisfied by "id: linear_adopt_ANYTHING",
	// so renaming the step away would leave this check passing.
	auto adopt = wf.find("id: linear_adopt\n");
	auto complete = wf.find("id: linear_complete\n");
	auto cancel = wf.find("name: Cancel releases left open behind this one");

	check(adopt != std::string::npos,
	      "CORE-954: the full-release hop must adopt the overtaken releases' issues");
	check(cancel != std::string::npos,
	      "CORE-954: the cancel sweep must still exist");

	if (adopt == std::string::npos || cancel == std::string::npos)
		return;

	check(adopt < cancel,
	      "CORE-954: issues must be adopted BEFORE the releases holding them are cancelled");

	if (complete != std::string::npos) {
		// Completion fires the pipeline's rolloverIssuesOnCompletion
		// and autoGenerateReleaseNotesOnCompletion, so the release has
		// to be holding everything by then.
		check(adopt < complete,
		      "CORE-954: adoption must precede `complete`, which is what fires the pipeline's rollover and notes generation");
	}

	// The scan range is the whole point: the previous full release, not the
	// previous build. A narrower base would cover none of the overtaken
	// releases and the step would be decorative.
	auto adopt_block = wf.substr(adopt, 1400);

	// The whole `base_ref:` line, not just the output name: the step's own
	// `if:` guard also mentions linear_base_tag, so a bare substring search
	// stays true even when base_ref is repointed at a narrower tag.
	check(adopt_block.find(
		      "base_ref: ${{ steps.version.outputs.linear_base_tag }}") !=
		      std::string::npos,
	      "CORE-954: the adopt step must scan from linear_base_tag (the previous FULL release), or it covers none of the overtaken builds");

	// And the sweep must not run if adoption did not.
	auto cancel_block = wf.substr(cancel, 900);

	check(cancel_block.find("steps.linear_adopt.outcome == 'success'") !=
		      std::string::npos,
	      "CORE-954: the cancel sweep must be gated on the adoption succeeding -- otherwise a failed adopt still retires the releases holding the issues");
}

// --- CORE-968: the WER gate's leading-frame skip must stay CONDITIONAL.
//
// Our frames being on the stack is not evidence the crash is ours -- when the
// fault happens inside our handler they are there by construction (SELIVE-1Y,
// where obs-websocket's destructor aborted and our handler died on its corrupt
// heap). But skipping them unconditionally is just as wrong: a __fastfail
// raised directly by our own code also has our frame innermost, and that is the
// crash class this module exists to capture.
//
// Frame position cannot separate the two. Only seHandlerActive can, which is why
// this check pins BOTH halves: the flag must be published by the handler, and
// the module's skip must be derived from it rather than hard-coded either way.
static void check_wer_skip_is_conditional_on_the_handler_flag()
{
	auto header = slurp("streamelements/SEWerRegistration.h");

	check(header.find("DWORD seHandlerActive;") != std::string::npos,
	      "CORE-968: the registration block must carry seHandlerActive");

	auto handler =
		slurp("streamelements/SESentryCrashHandler.cpp");

	check(handler.find("s_werRegistration.seHandlerActive = 1;") !=
		      std::string::npos,
	      "CORE-968: the crash handler must publish that it is on the stack");
	check(handler.find("s_werRegistration.seHandlerActive = 0;") !=
		      std::string::npos,
	      "CORE-968: it must also clear the flag, or every later crash looks like one inside the handler");

	auto module = slurp("streamelements/SEWerModule.cpp");

	// The skip must be derived from the flag. Anchored on the assignment so
	// that hard-coding it TRUE or FALSE -- the two ways to get this wrong --
	// both fail here.
	check(module.find(
		      "BOOL skippingOwnLeadingFrames = registration->seHandlerActive") !=
		      std::string::npos,
	      "CORE-968: the skip must be conditional on seHandlerActive; hard-coding it FALSE reports other plug-ins' crashes as ours, and TRUE declines fast-fails raised by our own code");
}

// --- CORE-967: the consent prompt must not pump foreign messages.
//
// DialogBoxIndirectParamW runs the standard modal loop, which dispatches every
// message queued for the thread. On a crash path that is fatal rather than
// untidy: the fault that brought us here is frequently a half-destroyed widget,
// and letting Qt repaint the main window inside the prompt touches it again.
//
// SELIVE-1Z is that loop, in production:
//
//   restoreState -> _purecall -> handler -> Prompt -> DispatchMessageWorker
//     -> QWidgetRepaintManager::paintAndFlush -> _purecall AGAIN -> abort
//
// The second fault is on the same thread, nested inside the handler still
// reporting the first, and kills the process mid-collection. s_insideExceptionFilter
// cannot save it -- same thread, nothing to wait for.
//
// Measured before and after with a standalone harness: the DialogBox version
// dispatched 202 foreign messages while the prompt was up; the isolated loop
// dispatched 0, with the dialog behaving identically.
//
// --- CORE-968, second half: the gate judges BELOW the handler's frame.
//
// seHandlerActive alone is not enough. A fail-fast raised inside our handler --
// heap corruption, which is how most of these arrive -- puts ntdll's reporter
// innermost, so the leading-run skip disengages on the very first frame, skips
// nothing, and our handler frame further down is then read as proof the crash
// is ours. Measured on SELIVE-8K: 4,338 users' crashes, almost all of them
// libobs's or OBS's own, claimed and reported under a single title taken from
// ntdll's innermost frame.
//
// So the handler publishes WHERE it is, and the module discards everything at
// or below that frame. This is exactly the shape a later tidy-up would unify
// back into the leading-run skip, which is why it is pinned here.
//
static void check_wer_gate_judges_below_the_handler_frame()
{
	auto header = slurp("streamelements/SEWerRegistration.h");

	check(header.find("uint64_t seHandlerStackPointer;") !=
		      std::string::npos,
	      "CORE-968: the registration block must carry the handler's frame address");

	auto handler = slurp("streamelements/SESentryCrashHandler.cpp");

	check(handler.find("s_werRegistration.seHandlerStackPointer =") !=
		      std::string::npos,
	      "CORE-968: the crash handler must publish where its frame is");
	check(handler.find("s_werRegistration.seHandlerStackPointer = 0;") !=
		      std::string::npos,
	      "CORE-968: it must also clear it, or a later crash is judged against a stale frame");

	// WHERE it publishes (CORE-4749). A local inside HandleFatalException
	// left the abort door's own frames -- SentryAbortHandler and
	// SentryPurecallHandler, both ours -- above the line, and foreign
	// purecalls were claimed on their strength. The boundary must come
	// from the fault frame: the door's context advanced past its
	// plumbing, the same frame sentry is handed.
	check(handler.find("SEStackBoundaryBelowFrame(&faultFrame)") !=
		      std::string::npos,
	      "CORE-4749: the WER boundary must be measured from the fault frame, not from a local inside the handler");
	check(handler.find("AdvanceContextPastCrashPlumbing(&faultFrame)") !=
		      std::string::npos,
	      "CORE-4749: on the abort door that frame is only reached by advancing past the plumbing first");

	// The comparison can wrap, so flatten before looking for it.
	std::string src =
		strip_line_comments(slurp("streamelements/SEWerModule.cpp"));

	std::string flat;
	flat.reserve(src.size());

	for (std::size_t i = 0; i < src.size(); ++i) {
		if (!std::isspace(static_cast<unsigned char>(src[i])))
			flat += src[i];
	}

	check(flat.find("frame.AddrStack.Offset<=handlerStackPointer") !=
		      std::string::npos,
	      "CORE-968: the module must discard frames at or below the handler's own frame");
}

static void check_consent_prompt_does_not_pump_foreign_messages()
{
	auto dialog = slurp("streamelements/SECrashConsentDialog.cpp");

	check(dialog.find("DialogBoxIndirectParamW(") == std::string::npos,
	      "CORE-967: the prompt must not use DialogBoxIndirectParamW -- its modal loop dispatches Qt's messages and re-enters the crash");

	check(dialog.find("RunIsolatedDialogLoop(dialog, state)") !=
		      std::string::npos,
	      "CORE-967: the prompt must be pumped by RunIsolatedDialogLoop, which dispatches only its own messages");

	check(dialog.find("CreateDialogIndirectParamW(") != std::string::npos,
	      "CORE-967: the dialog must be created modeless for that loop to drive it");

	// The anti-spin measure. WM_PAINT is not consumed by GetMessage; it is
	// regenerated until the update region is cleared, so discarding a
	// foreign paint without validating it spins this loop at 100% CPU for
	// as long as the prompt is up -- up to the five-minute CORE-862
	// watchdog.
	check(dialog.find("::ValidateRect(msg.hwnd, NULL)") != std::string::npos,
	      "CORE-967: a discarded foreign WM_PAINT must be validated, or the isolated loop spins at 100% CPU");

	// EndDialog only works for DialogBox*; leaving it behind would mean the
	// prompt never closes and the watchdog kills the process every time.
	check(dialog.find("::EndDialog(") == std::string::npos,
	      "CORE-967: EndDialog does not end a modeless dialog -- the prompt would hang until the watchdog terminated the process");
}

// --- CORE-967: Qt::NoDockWidgetArea is not a valid addDockWidget() argument.
//
// checkDockWidgetArea() accepts only Left/Right/Top/Bottom. Anything else is
// rejected with "QMainWindow::addDockWidget: invalid 'area' argument" and the
// call returns having done nothing, so the dock is never registered in
// QMainWindowLayout -- while the caller carries on treating it as though it
// were, floating it and, in the worst version of this, draining the event queue
// between two setFloating() calls.
//
// The layout is then inconsistent, and QMainWindow::restoreState() walks that
// structure on the next scene-collection change. SELIVE-1Z faults there, in
// QLayout::totalMinimumSize, on a pure virtual.
//
// This was not theoretical: every OBS log on an affected machine carried four of
// those warnings per start. A portable A/B measured 1 before and 0 after (the
// other three need SE.Live docks, which need a login).
//
// A floating dock is made by adding it to a real area and then floating it.
static void check_no_dock_is_added_to_an_invalid_area()
{
	static const char *const sources[] = {
		"streamelements/SEWidgetManager.cpp",
		"streamelements/SEWorkerManager.cpp",
		"streamelements/SEMain.cpp",
		"streamelements/SEBrowserWidgetManager.cpp",
	};

	// Matches the argument as written at a call site, across the line break
	// clang-format is fond of putting after the opening paren.
	std::regex bad(R"(addDockWidget\(\s*Qt::NoDockWidgetArea)");

	for (const char *src : sources) {
		auto code = slurp(src);

		if (std::regex_search(code, bad)) {
			std::fprintf(stderr,
				     "FAIL: CORE-967: %s calls addDockWidget(Qt::NoDockWidgetArea), which Qt rejects outright -- the dock is never added and the layout restoreState walks is left inconsistent\n",
				     src);
			++failures;
		}
	}

	// The theme listener is a QDockWidget in the main window, so saveState()
	// and restoreState() identify it by objectName. Qt requires one to be
	// set for every dock in the window; this had none.
	auto global = slurp("streamelements/SEMain.cpp");

	check(global.find("m_themeChangeListener->setObjectName(") !=
		      std::string::npos,
	      "CORE-967: the theme-change dock must have an objectName -- saveState/restoreState identify docks by it");
}

// --- CORE-979: no config_t handle may escape through an early return.
//
// updater.cpp opens config_t handles and closes them at the bottom of the
// function. Two `return` statements sat between an open and its close, and both
// walked out with the handle still open:
//
//   prompt_for_update    -- the "Skip this version" path. skip_version is
//                           sticky, so for anyone who has ever skipped a
//                           version this leaked once per OBS start, forever.
//   the manifest lambda  -- the "cannot update while streaming/recording"
//                           path, which for a streaming tool is not an edge
//                           case.
//
// The first is where the `reference count balance = 1 (0 is good)` logged at
// every clean shutdown came from; a SETRACE level-2 dump named it outright:
//
//   + updater.cpp:467 : count(1) config   AddRefs (1), DecRefs (0)
//
// It is worth a static gate because the runtime signal is so easy to miss: it
// needs ENABLE_SETRACE on, a clean shutdown, and someone reading the log --
// and it does not reproduce at all on a fresh profile, where skip_version has
// never been written and the early return is never taken.
//
// Walks the file in source order tracking which handles are open. Any `return`
// reached while one is fails. Comments are stripped first, or the prose in the
// fix ("this early return used to...") would trip the scan.
static void check_no_config_handle_escapes_an_early_return()
{
	auto src = slurp("streamelements/updater/updater.cpp");

	// Strip // comments line by line, then join. Joining is what lets the
	// scan see a config_close(...) that clang-format has wrapped over three
	// lines, as it does at the deeper indentation levels in this file.
	std::string code;
	std::istringstream lines(src);
	std::string line;

	while (std::getline(lines, line)) {
		auto comment = line.find("//");

		if (comment != std::string::npos)
			line.erase(comment);

		code += line;
		code += ' ';
	}

	// Tokens of interest, matched in the order they appear.
	std::regex token(
		R"(config_open\s*\(\s*&\s*(\w+)|SETRACE_DECREF\s*\(\s*(\w+)|\breturn\b)");

	std::vector<std::string> open;

	for (auto it = std::sregex_iterator(code.begin(), code.end(), token);
	     it != std::sregex_iterator(); ++it) {
		const std::smatch &m = *it;

		if (m[1].matched) {
			open.push_back(m[1].str());
			continue;
		}

		if (m[2].matched) {
			auto found =
				std::find(open.begin(), open.end(), m[2].str());

			if (found != open.end())
				open.erase(found);

			continue;
		}

		// A return, with a handle still open.
		if (!open.empty()) {
			std::fprintf(
				stderr,
				"FAIL: CORE-979: updater.cpp returns with '%s' still open -- config_close it before leaving, or it leaks once per OBS start\n",
				open.front().c_str());
			++failures;

			// Report each handle once; otherwise one missing close
			// buries the output under every later return.
			open.clear();
		}
	}
}

// --- The WYVRN SDK must never be built with its signature check disabled.
//
// deps/wyvrn-sdk/UnicodeWyvrnAPI.cpp reads
// NO_CHECK_WYVRNSDK_LIBRARY_SIGNATURE, and defining it skips the Authenticode
// verification that RzChromatic64.dll is signed by Razer -- on a DLL that is
// then LoadLibrary'd into the OBS process. It is a debugging convenience in
// Razer's sample that must not follow the code into a shipping build.
//
// Checked in CMakeLists.txt rather than in a source file, because that is
// where such a define would plausibly be added: as an add_compile_definitions
// or a target_compile_definitions entry alongside the vendored sources.
static void check_wyvrn_signature_check_is_not_disabled()
{
	auto cmake = slurp("CMakeLists.txt");

	std::regex bad(R"(NO_CHECK_WYVRNSDK_LIBRARY_SIGNATURE)");

	// The comment in CMakeLists.txt naming the symbol is expected; a
	// *define* of it is not. Match only the forms that would actually
	// define it, so the explanatory comment does not trip the gate.
	std::regex defined(
		R"((add_compile_definitions|target_compile_definitions|add_definitions)\s*\([^)]*NO_CHECK_WYVRNSDK_LIBRARY_SIGNATURE)");

	check(count_matches(cmake, defined) == 0,
	      "WYVRN: CMakeLists.txt must never define NO_CHECK_WYVRNSDK_LIBRARY_SIGNATURE "
	      "(it skips Authenticode verification of RzChromatic64.dll)");

	// The vendored sources are meant to be unmodified, so the symbol must
	// still only ever be *read* there, never defined.
	auto sdk = slurp("deps/wyvrn-sdk/UnicodeWyvrnAPI.cpp");

	std::regex sdk_defined(
		R"(#\s*define\s+NO_CHECK_WYVRNSDK_LIBRARY_SIGNATURE)");

	check(count_matches(sdk, sdk_defined) == 0,
	      "WYVRN: deps/wyvrn-sdk/UnicodeWyvrnAPI.cpp must not define "
	      "NO_CHECK_WYVRNSDK_LIBRARY_SIGNATURE");

	// And the guard itself must still be there -- a vendored-source update
	// that dropped the check entirely would otherwise pass silently.
	check(count_matches(sdk, bad) >= 1,
	      "WYVRN: deps/wyvrn-sdk/UnicodeWyvrnAPI.cpp no longer references "
	      "NO_CHECK_WYVRNSDK_LIBRARY_SIGNATURE -- has the signature check been "
	      "removed from the vendored SDK?");
}

// --- Scene-signal handler data must not be freed while it is still in use.
//
// Each scene has a child SESignalHandlerData, and every OBS signal on that
// scene and its sources is connected with it. Its lifetime is a per-scene
// count that groups fold into. libobs announces a group's removal but not
// always its creation -- obs_scene_add_group(), which is how SE.Live creates
// groups, emits no item_add -- so removing or ungrouping such a group took
// back a count that was never added, and the scene's handler data was deleted
// while its signals were still connected (CORE-1715, SELIVE-74/6C/6F/5M/4Y/
// 4W/65/5T/44/3X). Reproduced in OBS with a script: 14 use-after-free calls
// before the fix, 0 after.
//
// Asserts the fixed shape, each part of which was independently wrong:
//   * a group's removal is only subtracted if its add was counted;
//   * the retired child is deleted, and Release() called, outside the lock;
//   * GetVideoCompositionId() answers from the root, because children never
//     cache the id and every signal is connected with a child;
//   * no queued task holds per-scene handler data or the raw signal pointer;
//   * process_scene_item_remove reads what it needs before
//     remove_scene_signals() can delete the handler data;
//   * the scene-item dispatch never takes the composition fallback -- which
//     walks OBS's scene QListWidget -- off the UI thread.
static std::string function_body(const std::string &src,
				 const std::string &marker)
{
	const auto begin = src.find(marker);
	if (begin == std::string::npos)
		return std::string();

	const auto open = src.find('{', begin);
	if (open == std::string::npos)
		return std::string();

	int depth = 0;
	for (std::size_t i = open; i < src.size(); ++i) {
		if (src[i] == '{')
			++depth;
		else if (src[i] == '}' && --depth == 0)
			return src.substr(open, i - open + 1);
	}

	return std::string();
}

static void check_scene_signal_handler_lifetime()
{
	const std::string hpp = strip_line_comments(
		slurp("streamelements/SEObsSceneManager.hpp"));
	const std::string cpp = strip_line_comments(
		slurp("streamelements/SEObsSceneManager.cpp"));

	const std::string remove =
		function_body(hpp, "void RemoveSceneRefAtRoot(");
	check(!remove.empty(),
	      "scene signals: SESignalHandlerData::RemoveSceneRefAtRoot() not "
	      "found -- has the per-scene count moved? (CORE-1715)");

	if (!remove.empty()) {
		const auto groupCheck =
			remove.find("m_groups_refcount.find(group)");
		const auto decrement =
			remove.find("--m_scenes_refcount[scene]");

		check(groupCheck != std::string::npos &&
			      decrement != std::string::npos &&
			      groupCheck < decrement,
		      "scene signals: RemoveSceneRefAtRoot() must check that a "
		      "group's add was counted before subtracting it -- "
		      "obs_scene_add_group() emits no item_add (CORE-1715)");

		const auto del = remove.find("delete retired;");
		const auto release = remove.find("Release();");
		const auto lockScopeEnd = remove.find("m_scenes.erase(scene);");

		check(del != std::string::npos &&
			      release != std::string::npos &&
			      lockScopeEnd != std::string::npos &&
			      lockScopeEnd < del && del < release,
		      "scene signals: RemoveSceneRefAtRoot() must delete the "
		      "retired child and call Release() after the scene lock is "
		      "released -- Release() can delete this object (CORE-1715)");
	}

	check(hpp.find("delete m_scenes[") == std::string::npos,
	      "scene signals: a per-scene child is deleted in place "
	      "(delete m_scenes[...]) -- retire it and delete it outside "
	      "the lock (CORE-1715)");

	const std::string compositionId =
		function_body(hpp, "std::string GetVideoCompositionId()");
	check(compositionId.find("m_parent->GetVideoCompositionId()") !=
		      std::string::npos,
	      "scene signals: GetVideoCompositionId() must forward to the root; "
	      "children never cache the id, and every signal is connected "
	      "with a child (CORE-1715)");

	// No queued task may hold per-scene handler data or the raw signal
	// pointer: a child is deleted without draining the queue.
	const std::string enqueue = "EnqueueAsyncTask(";
	std::size_t tasks = 0;
	for (auto p = cpp.find(enqueue); p != std::string::npos;
	     p = cpp.find(enqueue, p + 1)) {
		const std::string task = function_body(cpp.substr(p), "[");
		++tasks;

		check(task.find("signalHandlerData") == std::string::npos &&
			      task.find("my_data") == std::string::npos,
		      "scene signals: a task queued with EnqueueAsyncTask() "
		      "refers to signalHandlerData or my_data -- capture the "
		      "root and resolved values instead (CORE-1715)");
	}
	check(tasks >= 2,
	      "scene signals: expected the delayed scene-item and scene-update "
	      "tasks in SEObsSceneManager.cpp (CORE-1715)");

	const std::string itemRemove =
		function_body(cpp, "static void process_scene_item_remove(");
	const auto read = itemRemove.find("->ObsSceneManager()");
	const auto removeGroup =
		itemRemove.find("remove_scene_signals(group_scene");
	check(read != std::string::npos && removeGroup != std::string::npos &&
		      read < removeGroup,
	      "scene signals: process_scene_item_remove() must read "
	      "m_obsSceneManager before remove_scene_signals(), which can "
	      "delete the handler data (CORE-1715)");

	//
	// Anchored on the tail of the signature, not the head: the parameter
	// list has changed once already (the composition manager is injected
	// now), and a head anchor made this check pass vacuously --
	// function_body() returned nothing, so the guard read as absent
	// rather than as unfound.
	//
	const std::string dispatch = function_body(
		cpp, "std::string eventName, bool serializeDetails = true)");

	check(!dispatch.empty(),
	      "scene signals: cannot find the one-event "
	      "dispatch_sceneitem_event overload -- this invariant needs its "
	      "anchor updated; it is not reporting a missing guard");

	const auto guard =
		dispatch.find("if (!videoComposition && !onUiThread)");
	const auto serialize = dispatch.find("SerializeSourceAndSceneItem(");
	check(guard != std::string::npos && serialize != std::string::npos &&
		      guard < serialize,
	      "scene signals: the scene-item dispatch must not reach "
	      "SerializeSourceAndSceneItem() with a null composition off the "
	      "UI thread -- its fallback walks OBS's scene QListWidget "
	      "(CORE-1715)");
}

// --- A dock leaves the paint tree before it is destroyed, and says so.
//
// Qt aborts in _purecall when a virtual call reaches an object whose vtable is
// in the construction or destruction state: a widget painted while it is being
// destroyed. QMainWindow::removeDockWidget() hides a dock but leaves it
// parented, and destroying our browser widget spins a nested event loop inside
// obs-browser's closeBrowser() -- which is exactly when a repaint can walk into
// a half-destroyed widget (CORE-1922, SELIVE-8G; CORE-777 is the same
// mechanism reached from the event queue).
//
// Two halves, both asserted here:
//   * hide() and setParent(nullptr) run before either delete;
//   * both destruction paths carry an SEWidgetTeardownScope, so a crash during
//     one says which widget it was -- the whole point, since Qt ships no
//     symbols and no StreamElements frame appears in these stacks.
//
// The browser widget's marker must also strip the URL's query string. Those
// carry access tokens and this value ends up on a crash report.
static void check_widget_teardown_leaves_the_paint_tree()
{
	const std::string utils = strip_line_comments(
		slurp("streamelements/SEUtils/SEDockUtils.cpp"));

	const std::string deleteDock =
		function_body(utils, "void SEDeleteDockWidgetWhenSafe(");

	check(!deleteDock.empty(),
	      "widget teardown: SEDeleteDockWidgetWhenSafe() not found -- has "
	      "dock destruction moved? Point this invariant at it (CORE-1922)");

	if (!deleteDock.empty()) {
		const auto hidden = deleteDock.find("dock->hide();");
		const auto later = deleteDock.find("deleteLater();");
		const auto now = deleteDock.find("delete dock.data();");
		const auto marked = deleteDock.find("SEWidgetTeardownScope");

		check(hidden != std::string::npos &&
			      later != std::string::npos &&
			      now != std::string::npos && hidden < later &&
			      hidden < now,
		      "widget teardown: the dock must be hidden before it is "
		      "destroyed -- removeDockWidget() leaves it parented and a "
		      "repaint can still reach it (CORE-1922)");

		// The unparenting that matters is the one on the destroy path,
		// not the one in the early-return branch above it -- which is
		// why the count matters as much as the position: with only one,
		// the early branch alone would satisfy this.
		const auto unparented =
			deleteDock.rfind("dock->setParent(nullptr);");
		std::size_t unparentings = 0;
		for (auto p = deleteDock.find("dock->setParent(nullptr);");
		     p != std::string::npos;
		     p = deleteDock.find("dock->setParent(nullptr);", p + 1))
			++unparentings;

		check(unparentings >= 2 && unparented != std::string::npos &&
			      unparented < later && unparented < now,
		      "widget teardown: the dock must be unparented before it is "
		      "destroyed, so a repaint cannot walk into it (CORE-1922)");

		check(marked != std::string::npos && marked < now,
		      "widget teardown: the synchronous delete must carry an "
		      "SEWidgetTeardownScope, or a crash during it cannot name "
		      "the widget (CORE-1922)");
	}

	const std::string browser = strip_line_comments(
		slurp("streamelements/SEBrowserWidget.cpp"));

	const auto removeView = function_body(
		browser, "void SEBrowserWidget::RemoveVideoCompositionView()");
	const auto clearView =
		removeView.find("m_activeVideoCompositionViewWidget.clear();");
	const auto clearContainer = removeView.find(
		"m_activeVideoCompositionViewWidgetContainer.clear();");
	const auto hideView = removeView.find("view->hide();");
	const auto stopView = removeView.find("view->Destroy();");
	const auto deleteView = removeView.find("delete view.data();");
	const auto deleteContainer =
		removeView.find("delete container.data();");

	check(removeView.find("setParent(") == std::string::npos &&
		      clearView < hideView && clearContainer < hideView &&
		      hideView < stopView && stopView < deleteView &&
		      deleteView < deleteContainer &&
		      deleteContainer != std::string::npos,
	      "SELIVE-2T9: clear the tracked preview, stop its display and "
	      "delete both widgets in place without moving repaint entries");

	const std::string destroy = function_body(
		browser, "void SEBrowserWidget::DestroyBrowser()");

	check(!destroy.empty(),
	      "widget teardown: SEBrowserWidget::DestroyBrowser() "
	      "not found (CORE-1922)");

	if (!destroy.empty()) {
		check(destroy.find("SEWidgetTeardownScope") !=
			      std::string::npos,
		      "widget teardown: DestroyBrowser() must carry an "
		      "SEWidgetTeardownScope -- it spins a nested event loop, "
		      "which is when the repaint that crashes runs (CORE-1922)");

		check(destroy.find("find_first_of(\"?#\")") !=
			      std::string::npos,
		      "widget teardown: the marker must strip the URL's query "
		      "string; those carry access tokens and this value is "
		      "reported on a crash (CORE-1922)");
	}

	// And the crash path has to report it, or none of the above is visible.
	const std::string context = strip_line_comments(
		slurp("streamelements/SECrashContext.cpp"));

	check(context.find("selive.widget.destroying") != std::string::npos &&
		      context.find("SEWidgetTeardownScope::Current()") !=
			      std::string::npos,
	      "widget teardown: the crash context must report "
	      "selive.widget.destroying from SEWidgetTeardownScope::Current() "
	      "(CORE-1922)");

	const std::string sentry = strip_line_comments(
		slurp("streamelements/SESentryCrashHandler.cpp"));

	check(sentry.find("selive.widget.destroying") != std::string::npos,
	      "widget teardown: selive.widget.destroying must be tag-worthy, or "
	      "it cannot be searched for in Sentry (CORE-1922)");
}

// --- Every WYVRN SDK entry point must be called from the SDK thread only.
//
// The Chroma stack beneath the SDK is COM-based and thread-affine: CoreInitSDK,
// CoreSetEventName and CoreUnInit must all run on the same thread. The manager
// guarantees that by confining them to ThreadProc(). A call added anywhere else
// would compile, work most of the time, and fail as a rare crash on a user's
// machine -- which is exactly what this gate exists to prevent.
static void check_wyvrn_sdk_calls_stay_on_the_sdk_thread()
{
	auto src = slurp("streamelements/SERazerWyvrnManager.cpp");

	const std::string marker =
		"void SERazerWyvrnManager::ThreadProc()";
	auto begin = src.find(marker);
	check(begin != std::string::npos,
	      "WYVRN: SERazerWyvrnManager.cpp must define ThreadProc()");
	if (begin == std::string::npos)
		return;

	// ThreadProc runs to the start of the next member definition.
	auto end = src.find("\nStreamElementsRazerWyvrnManager::", begin);
	auto end2 =
		src.find("\nvoid SERazerWyvrnManager::", begin + 1);
	if (end2 != std::string::npos &&
	    (end == std::string::npos || end2 < end))
		end = end2;
	if (end == std::string::npos)
		end = src.size();

	std::regex call(
		R"(WyvrnSDK::WyvrnAPI::(CoreInitSDK|CoreSetEventName|CoreUnInit|InitAPI|UninitAPI))");

	const std::size_t inside =
		count_matches(src.substr(begin, end - begin), call);
	const std::size_t total = count_matches(src, call);

	check(total >= 5,
	      "WYVRN: expected the SDK entry points to be called at all "
	      "(CoreInitSDK / CoreSetEventName / CoreUnInit / InitAPI / UninitAPI)");

	check(inside == total,
	      "WYVRN: every WyvrnSDK::WyvrnAPI:: call must be inside ThreadProc() -- "
	      "the SDK is thread-affine and must be entered only from the thread "
	      "that ran CoreInitSDK");
}

// --- WYVRN must report the CoreInitSDK result, and only that.
//
// Init runs on the SDK thread seconds after startup, and nothing outside the
// machine can see how it went: the status goes to a page that may not be
// loaded yet and to a LOG_INFO line on the user's own disk. The analytics
// event is the only answer to "for the users who have the Razer SDK, does it
// actually come up" -- so a branch that forgets to fire one does not fail
// anything. It silently removes a cohort from the numbers.
//
// Two outcomes, two names, two calls: CoreInitSDK succeeded, or it ran and
// refused.
//
// The scope is the point, and it is the half a later change undoes while
// believing it is widening the coverage. Two paths deliberately report
// NOTHING, because neither has a CoreInitSDK result to report: a machine
// with no usable Razer SDK -- dllNotFound, which also covers InitAPI never
// loading the API layer, and dllInvalidSignature -- and a shutdown that
// arrived while the call was still running and discarded its answer. So
// these two events do not add up to the number of sessions, by design, and
// the failure call has to stay guarded on InitFailed.
//
// The count is exact rather than a floor, so a third event -- or a second
// kind of WYVRN telemetry on this thread -- has to come here and say what it
// is.
static void check_wyvrn_init_reports_its_outcome_to_analytics()
{
	const std::string src = strip_line_comments(
		slurp("streamelements/SERazerWyvrnManager.cpp"));

	const std::string body =
		function_body(src, "void SERazerWyvrnManager::ThreadProc()");

	check(!body.empty(),
	      "WYVRN: SERazerWyvrnManager.cpp must define ThreadProc()");

	const std::string track = function_body(
		src, "void SERazerWyvrnManager::TrackInitOutcome(");

	check(!track.empty(),
	      "WYVRN: SERazerWyvrnManager.cpp must define TrackInitOutcome() "
	      "-- it is the only report of how init went");

	if (body.empty() || track.empty())
		return;

	//
	// One name per CoreInitSDK outcome. They are the dashboard's
	// vocabulary, so a rename here is a rename there.
	//
	const char *const names[] = {
		"\"se_live_razer_wyvrn_initialized\"",
		"\"se_live_razer_wyvrn_init_failed\"",
	};

	for (const char *const name : names) {
		const auto at = body.find(name);

		const std::string missing =
			std::string("WYVRN: ThreadProc() must report ") + name +
			" -- a CoreInitSDK outcome with no analytics event "
			"drops that whole cohort out of the numbers, and "
			"nothing else fails";

		check(at != std::string::npos, missing.c_str());

		if (at == std::string::npos)
			continue;

		//
		// Per call site rather than as a count over the whole body:
		// the log line beside these calls also spells
		// SERazerWyvrnStatusToString, so a count would stay satisfied
		// by it while one call quietly passed a literal of its own.
		// The argument list runs to the first ");" after the name --
		// no argument in any of the three ends in one.
		//
		const auto close = body.find(");", at);
		const std::string call = close == std::string::npos
						 ? std::string()
						 : body.substr(at, close - at);

		const std::string vocabulary =
			std::string("WYVRN: the ") + name +
			" event must take its status from "
			"SERazerWyvrnStatusToString, so the dashboard, "
			"getHostCapabilities and the log cannot disagree "
			"about what a status means";

		check(call.find("SERazerWyvrnStatusToString") !=
			      std::string::npos,
		      vocabulary.c_str());
	}

	check(count_matches(body, std::regex(R"(TrackInitOutcome\()")) == 2,
	      "WYVRN: exactly two TrackInitOutcome calls, one per CoreInitSDK "
	      "outcome. A third event -- or a second kind of WYVRN telemetry "
	      "on this thread -- needs its own name and this count raised "
	      "deliberately");

	//
	// The scope, pinned, because it is what a later change undoes while
	// believing it is widening the coverage: no usable SDK on the
	// machine is not a CoreInitSDK result and must not be reported.
	// Without the guard the failure event becomes a count of machines
	// with no Razer software, which is most of them, and the few
	// genuinely broken installations vanish inside it.
	//
	check(body.find("if (status == SERazerWyvrnStatus::InitFailed)") !=
		      std::string::npos,
	      "WYVRN: the failure event must stay guarded on InitFailed. "
	      "dllNotFound and dllInvalidSignature mean there was no SDK to "
	      "initialise -- not a failure, and not an outcome of the "
	      "CoreInitSDK call this telemetry reports");

	//
	// And the other silent path: a shutdown that arrived mid-call
	// discarded the answer, so there is no result to report.
	//
	check(body.find("ShuttingDown),") == std::string::npos,
	      "WYVRN: the abandoned path must not report an outcome -- "
	      "shutdown discarded whatever CoreInitSDK answered, so there is "
	      "no result to send and ShuttingDown is not one");

	//
	// The field set is what a dashboard selects on. Renaming one here
	// empties a column there rather than failing anything.
	//
	const char *const fields[] = {
		"\"wyvrn_status\"",
		"\"wyvrn_rzresult\"",
		"\"wyvrn_init_duration_ms\"",
	};

	for (const char *const field : fields) {
		const std::string msg =
			std::string(
				"WYVRN: TrackInitOutcome must still send ") +
			field +
			" -- it is a column in the dashboard, and renaming "
			"it here empties that column instead of failing";

		check(track.find(field) != std::string::npos, msg.c_str());
	}

	//
	// Guarded, because this runs on the SDK thread: a null dereference
	// there takes OBS down with no dialog and nothing pointing here.
	//
	check(track.find("if (!m_analyticsEventsManager)") != std::string::npos,
	      "WYVRN: TrackInitOutcome must bail on a null analytics manager "
	      "-- it runs on the SDK thread, where a crash has no dialog and "
	      "no obvious cause");
}

// --- The analytics manager's shared state must be atomic.
//
// AddRawEvent runs on whichever thread tracked the event: the Qt thread for
// a dock click or the plug-in's own startup event, the crash handler's
// thread for the synchronous one, and the WYVRN SDK thread for the init
// outcome (CORE-1022). It used to read m_prevEventTime and then assign it,
// which across those threads is unsynchronised access to a non-atomic
// uint64_t -- undefined behaviour, not merely a stale "seconds since
// previous event". The same shape sat three lines away on the worker
// threads' stop flag, which the destructor writes while four of them read
// it in a loop condition nothing stops the compiler hoisting.
//
// Both are atomic now, and the timestamp is taken with one exchange so that
// "the previous event's time" is a value exactly one event can claim. An
// atomic load followed by an atomic store would remove the undefined
// behaviour and keep the lost update, which is why this check names the
// operation and not just the type.
static void check_the_analytics_managers_shared_state_is_atomic()
{
	const std::string hpp = strip_line_comments(
		slurp("streamelements/SEAnalyticsEventsManager.hpp"));
	const std::string cpp = strip_line_comments(
		slurp("streamelements/SEAnalyticsEventsManager.cpp"));

	check(hpp.find("std::atomic<uint64_t> m_prevEventTime") !=
		      std::string::npos,
	      "analytics: m_prevEventTime must be std::atomic<uint64_t> -- "
	      "AddRawEvent read-modify-writes it from the Qt thread, the "
	      "WYVRN SDK thread and the crash handler's thread");

	check(hpp.find("std::atomic<bool> m_taskConsumersKeepRunning") !=
		      std::string::npos,
	      "analytics: m_taskConsumersKeepRunning must be "
	      "std::atomic<bool> -- the destructor writes it while the four "
	      "worker threads read it in their loop condition, and a plain "
	      "bool there lets the compiler hoist the load out of the loop");

	//
	// m_startTime is the one that only looked shared: written once in the
	// constructor's initialiser list and read-only afterwards. const
	// keeps that true by compiler, and distinguishes it from the two
	// above without a reader having to go and check.
	//
	check(hpp.find("const uint64_t m_startTime") != std::string::npos,
	      "analytics: m_startTime must stay const -- it is read from "
	      "every tracking thread, and const is what says it is never "
	      "written after construction");

	const std::string body = function_body(
		cpp, "void SEAnalyticsEventsManager::AddRawEvent(");

	check(!body.empty(),
	      "analytics: AddRawEvent() not found -- has it moved?");

	if (body.empty())
		return;

	check(body.find("m_prevEventTime.exchange(") != std::string::npos,
	      "analytics: AddRawEvent must take the previous event's time "
	      "with a single m_prevEventTime.exchange(now). A load followed "
	      "by a store lets two events claim the same previous time and "
	      "lose one of the updates");

	//
	// Negative: no separate write left anywhere in the body.
	//
	check(body.find("m_prevEventTime =") == std::string::npos &&
		      body.find("m_prevEventTime.store(") == std::string::npos,
	      "analytics: AddRawEvent must not write m_prevEventTime "
	      "separately from reading it -- that is the same lost update "
	      "with only the undefined behaviour taken out");

	//
	// And the underflow guard, which is the half a reviewer deletes as
	// redundant.
	//
	check(body.find("now > prevEventTime") != std::string::npos,
	      "analytics: the seconds-since-previous-event subtraction must "
	      "be guarded. The exchange orders the writes, not the "
	      "os_gettime_ns calls before them, so the losing thread can see "
	      "a previous time later than its own now -- unsigned, that is "
	      "~584 years instead of 0");
}

// --- A null config_t must never reach libobs.
//
// GetConfigLocked() ignored config_open()'s result. libobs leaves the config null
// when it fails -- CONFIG_OPEN_ALWAYS creates the file, so a failure means the
// directory could not be written at all -- and every accessor handed that
// straight to libobs, which dereferences it at config->mutex without checking.
// That is an access violation reading 0x18 on the start-up path, so OBS could
// not finish launching: 30 users on 26.9.4.994 (CORE-1900, SELIVE-8A).
//
// Asserts the three halves of the fix:
//   * GetConfigLocked() checks the open result and bails out before it uses the
//     config;
//   * SaveConfigLocked() skips the in-memory fallback, which has no file and
//     would otherwise be written into the process working directory;
//   * no accessor passes GetConfigLocked() straight to a libobs config_* call,
//     and every null-safe helper actually tests the pointer.
static void check_config_never_hands_libobs_a_null_config()
{
	const std::string cpp = strip_line_comments(
		slurp("streamelements/SEConfig.cpp"));
	const std::string hpp = strip_line_comments(
		slurp("streamelements/SEConfig.hpp"));

	const std::string getConfig =
		function_body(cpp, "SEConfig::GetConfigLocked()");

	check(!getConfig.empty(),
	      "config: SEConfig::GetConfigLocked() not found -- has it "
	      "moved? Point this invariant at it (CORE-1900)");

	if (!getConfig.empty()) {
		const auto opened = getConfig.find("config_open(");
		const auto tested = getConfig.find("CONFIG_SUCCESS");
		const auto bailed = getConfig.find("return nullptr;");
		const auto used = getConfig.find("config_set_default_");

		check(opened != std::string::npos &&
			      tested != std::string::npos && tested > opened,
		      "config: GetConfigLocked() must check config_open()'s result -- "
		      "libobs leaves the config null when it fails (CORE-1900)");

		check(bailed != std::string::npos &&
			      used != std::string::npos && bailed < used,
		      "config: GetConfigLocked() must return before it uses a config "
		      "it could not open (CORE-1900)");
	}

	const std::string saveConfig =
		function_body(cpp, "void SEConfig::SaveConfigLocked()");

	check(saveConfig.find("m_configIsMemoryOnly") != std::string::npos,
	      "config: SaveConfigLocked() must skip the in-memory fallback, which has "
	      "no file -- config_save_safe() would write .tmp and .bak into the "
	      "working directory (CORE-1900)");

	// The trim that reads index -1 when the path comes back empty.
	check(cpp.find("[strlen(") == std::string::npos,
	      "config: a path is trimmed with [strlen(...) - 1], which writes to "
	      "index -1 when the path is empty -- measure it into a variable and "
	      "test it first (CORE-1900)");

	// Every accessor goes through the null-safe helpers instead. The
	// helpers call GetConfigLocked() themselves, so what is banned is
	// GetConfigLocked() appearing inside a libobs config_* call's arguments.
	for (const char *call : {"config_get_", "config_set_"}) {
		for (auto p = hpp.find(call); p != std::string::npos;
		     p = hpp.find(call, p + 1)) {
			// The call's own argument list, to its closing paren.
			const auto open = hpp.find('(', p);
			std::string args;
			int depth = 0;

			for (auto i = open;
			     i != std::string::npos && i < hpp.size(); ++i) {
				if (hpp[i] == '(')
					++depth;
				else if (hpp[i] == ')' && --depth == 0)
					break;

				args.push_back(hpp[i]);
			}

			check(args.find("GetConfigLocked()") ==
				      std::string::npos,
			      "config: an accessor in SEConfig.hpp "
			      "passes GetConfigLocked() to libobs directly; libobs "
			      "does not null-check it. Use the Read*/Write* "
			      "helpers (CORE-1900)");
		}
	}

	const char *helpers[] = {"ReadUint",  "ReadBool",  "ReadString",
				 "WriteUint", "WriteBool", "WriteStringLocked"};

	for (const char *helper : helpers) {
		const std::string body =
			function_body(hpp, std::string(" ") + helper +
						   "(const char *section");

		check(!body.empty(),
		      (std::string("config: the null-safe helper ") + helper +
		       "() is missing from SEConfig.hpp (CORE-1900)")
			      .c_str());

		if (body.empty())
			continue;

		// Each one must test the config before using it: a read returns
		// its default, a write does nothing.
		const bool guarded =
			body.find("config ?") != std::string::npos ||
			body.find("if (config)") != std::string::npos;

		check(guarded,
		      (std::string("config: ") + helper +
		       "() must check the config for null before handing it to "
		       "libobs (CORE-1900)")
			      .c_str());
	}
}

// SELIVE-2WA: the handle and its borrowed strings must stay alive for whole
// operations. A lock just inside GetConfigLocked() would not prevent the race.
static void check_config_operations_are_serialized_with_close()
{
	const auto hdr =
		strip_line_comments(slurp("streamelements/SEConfig.hpp"));
	const auto cpp =
		strip_line_comments(slurp("streamelements/SEConfig.cpp"));
	const std::regex guard(
		R"(^\{\s*std::lock_guard lock\(m_configMutex\);)");
	for (const char *method : {"ReadUint", "ReadBool", "ReadString",
				   "WriteUint", "WriteBool", "WriteString"}) {
		const auto body =
			function_body(hdr, std::string(" ") + method +
						   "(const char *section");
		check(std::regex_search(body, guard),
		      (std::string("SELIVE-2WA: ") + method +
		       " must hold the config lock for the whole operation")
			      .c_str());
	}

	const auto save = function_body(cpp, "SEConfig::SaveConfig()");
	const auto close =
		function_body(cpp, "SEConfig::CloseAndPreventFurtherReopens()");
	const auto finalSave = close.find("SaveConfigLocked();");
	const auto freeHandle = close.find("config_close(");
	const auto latch = close.find("m_closed = true;");
	check(std::regex_search(save, guard) &&
		      save.find("SaveConfigLocked();") != std::string::npos,
	      "SELIVE-2WA: save must hold the config lock");
	check(std::regex_search(close, guard) && finalSave < freeHandle &&
		      freeHandle < latch && latch != std::string::npos,
	      "SELIVE-2WA: the final save, close and latch must share one lock");

	const auto get = hdr.find("config_t *GetConfigLocked();");
	check(get != std::string::npos &&
		      hdr.rfind("public:", get) < hdr.rfind("private:", get),
	      "SELIVE-2WA: the raw handle must not escape to public callers");

	const auto contact =
		function_body(cpp, "SEConfig::SaveCrashReportContact");
	const std::regex tryThenCheck(
		R"(^\{\s*std::unique_lock lock\(m_configMutex, std::try_to_lock\);)"
		R"(\s*if \(!lock\)\s*return;\s*WriteStringLocked\()");
	check(hdr.find("QMutex m_configMutex;") != std::string::npos &&
		      std::regex_search(contact, tryThenCheck) &&
		      contact.find("SaveConfigLocked();") != std::string::npos,
	      "SELIVE-2WA: crash-time contact persistence must skip a busy config");
}

// --- A rejected file-server request must stop, not fall through.
//
// SELocalFilesystemHttpServer verifies a session signature before
// serving an absolute path. The rejection branch originally had no `return`: it
// set 429 and a JSON body, then carried on to open the file, attach a content
// provider for its bytes, and reset the status to 200. The bytes did not escape
// -- set_content had already claimed the body -- but that was cpp-httplib's
// precedence protecting the check rather than the check protecting anything,
// and the descriptor opened on that path leaked once per rejected request.
//
// This is the local file server that getAllRazerWyvrnEvents hands signed URLs
// into, so the guard matters at scale.
static void check_rejected_signature_stops_the_handler()
{
	auto src = slurp(
		"streamelements/SELocalFilesystemHttpServer.cpp");

	//
	// The call moved onto this class in CORE-757, so it is qualified and
	// wrapped across three lines now. Flattened for the shape of the
	// check, so that the invariant pins the rejection and not the
	// formatting -- and it still pins the negation, because a check whose
	// `!` went missing would accept every forged path.
	//
	std::string flat;
	flat.reserve(src.size());

	for (std::size_t i = 0; i < src.size(); ++i) {
		if (!std::isspace(static_cast<unsigned char>(src[i])))
			flat += src[i];
	}

	check(flat.find("if(!SELocalFilesystemHttpServer::"
			"VerifySessionSignedAbsolutePathURL(") !=
		      std::string::npos,
	      "file server: the session signature check must still be present, "
	      "and must still be a rejection");

	auto begin = src.find("VerifySessionSignedAbsolutePathURL(");
	check(begin != std::string::npos,
	      "file server: the session signature check must still be present");
	if (begin == std::string::npos)
		return;

	// The rejection block ends at the first closing brace at that
	// indentation; a `return` must appear before it.
	auto end = src.find("\n\t\t}", begin);
	check(end != std::string::npos,
	      "file server: could not find the end of the signature check block");
	if (end == std::string::npos)
		return;

	const std::string block = src.substr(begin, end - begin);

	std::regex ret(R"(\breturn\s*;)");
	check(count_matches(block, ret) >= 1,
	      "file server: the invalid-signature branch must return -- without it "
	      "the handler falls through, opens the file, and resets the status to 200");
}

// --- The crash path must never use a throwing std::filesystem overload.
//
// SECrashContext::Collect() walked the profile with a range-for
// over recursive_directory_iterator and the one-argument is_directory(). A
// folder that vanished mid-walk -- CEF churns its cache directories, and a
// crashing process is exactly when that is in flight -- threw
// filesystem_error inside the crash handler. Nothing caught it, so the
// handler aborted itself and the report of the original crash was replaced
// by its own (CORE-1714, SELIVE-5M).
//
// Checked across every crash-path source file, not just the one that bit:
//   * no range-for over a directory iterator (its operator++ throws);
//   * no directory-iterator variable advanced with ++;
//   * every call to a throwing std::filesystem operation passes an
//     std::error_code that is declared in the same file;
//   * no zero-argument directory_entry query (.is_directory() and friends).
static std::vector<std::string> top_level_args(const std::string &s,
					       std::size_t open)
{
	std::vector<std::string> args;
	std::string cur;
	int depth = 0;

	for (std::size_t i = open; i < s.size(); ++i) {
		const char c = s[i];

		if (c == '(') {
			if (depth++ == 0)
				continue;
		} else if (c == ')') {
			if (--depth == 0) {
				args.push_back(cur);
				return args;
			}
		} else if (c == ',' && depth == 1) {
			args.push_back(cur);
			cur.clear();
			continue;
		}

		cur.push_back(c);
	}

	return {}; // unbalanced: treat as no arguments
}

static std::string trim(const std::string &s)
{
	const auto b = s.find_first_not_of(" \t\r\n");
	if (b == std::string::npos)
		return std::string();
	const auto e = s.find_last_not_of(" \t\r\n");
	return s.substr(b, e - b + 1);
}

static bool is_ident_char(char c)
{
	return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

static bool is_space(char c)
{
	return std::isspace(static_cast<unsigned char>(c)) != 0;
}

static std::vector<std::size_t> find_all(const std::string &code,
					 const std::string &needle)
{
	std::vector<std::size_t> hits;
	for (auto p = code.find(needle); p != std::string::npos;
	     p = code.find(needle, p + 1))
		hits.push_back(p);
	return hits;
}

//
// Dependency injection, stage 1: the services a consumer was handed must not
// also be reachable through the global singleton from inside that consumer.
//
// The point of the refactor is lifetime -- an injected shared_ptr keeps the
// service alive exactly as long as its consumer needs it, instead of until
// SEMain::Shutdown() decides. A single surviving
// GetInstance()->GetX() defeats that for the whole object, because the
// shutdown ordering is back in charge on that path.
//
// Listed per consumer rather than globally: other reaches (mainWindow(), the
// config getters) are later stages and must not fail this check early.
//
static void check_injected_services_are_not_also_fetched_globally()
{
	struct Consumer {
		const char *file;
		const char *service;
	};

	const Consumer consumers[] = {
		{"streamelements/SEBackupManager.cpp", "GetCleanupManager"},
		{"streamelements/SEReportIssueDialog.cpp",
		 "GetPerformanceHistoryTracker"},
		{"streamelements/SEReportIssueDialog.cpp",
		 "GetAnalyticsEventsManager"},
		{"streamelements/SEVideoCompositionManager.cpp",
		 "GetWebsocketApiServer"},
		{"streamelements/SEAudioCompositionManager.cpp",
		 "GetWebsocketApiServer"},
		{"streamelements/SESharedVideoCompositionManager.cpp",
		 "GetWebsocketApiServer"},
		{"streamelements/SEObsActiveSceneTracker.cpp",
		 "GetWebsocketApiServer"},
		{"streamelements/SESharedVideoCompositionManager.cpp",
		 "GetVideoCompositionManager"},
		{"streamelements/SEObsActiveSceneTracker.cpp",
		 "GetVideoCompositionManager"},
		{"streamelements/SEOutput.cpp", "GetVideoCompositionManager"},
		{"streamelements/SEOutput.cpp", "GetAudioCompositionManager"},
	};

	for (const auto &consumer : consumers) {
		const std::string src =
			strip_line_comments(slurp(consumer.file));

		const bool reaches =
			src.find(std::string("GetInstance()")) !=
				std::string::npos &&
			src.find(consumer.service) != std::string::npos;

		const std::string message =
			std::string(consumer.file) + " still calls " +
			consumer.service +
			"() -- it is injected now, so use the member. "
			"Reaching through the singleton puts this object's "
			"lifetime back under Shutdown()";

		check(!reaches, message.c_str());
	}
}

static void check_state_persistence_borrows_the_managers_it_serializes()
{
	//
	// SEStatePersistence reads four managers that own widgets, and three
	// of them are in SEApiServices beside it. Owning them here would put
	// it inside the reference graph of the things it serializes; borrowing
	// keeps it out. It is safe because the container destroys its fields
	// in reverse declaration order and statePersistence is declared after
	// all four, so it dies first.
	//
	const std::string hpp = strip_line_comments(
		slurp("streamelements/SEStatePersistence.hpp"));

	const char *const borrowed[] = {"SEBrowserWidgetManager",
					"SEWorkerManager", "SEHotkeyManager",
					"SENativeObsUIControlsManager"};

	for (const char *const manager : borrowed) {
		const std::string owned = std::string("std::shared_ptr<") +
					  manager + "> m_";

		const std::string message =
			std::string("SEStatePersistence owns its ") + manager +
			" -- it borrows the managers it serializes, so that a "
			"manager whose destructor deletes widgets cannot be "
			"kept alive by the object that saves its state";

		check(hpp.find(owned) == std::string::npos, message.c_str());

		const std::string borrow = std::string(manager) + " *m_";

		check(hpp.find(borrow) != std::string::npos,
		      (std::string("SEStatePersistence no longer references ") +
		       manager +
		       " at all -- this invariant would then pass vacuously")
			      .c_str());
	}
}

static void check_widget_manager_does_not_own_state_persistence()
{
	//
	// The other half of the same rule. SEWidgetManager's deferred saves
	// need the persistence object, but it is destroyed before this
	// manager -- it borrows raw pointers to it and to three of its
	// siblings -- so a strong handle here would invert the order and
	// leave those pointers dangling.
	//
	const std::string hpp = strip_line_comments(
		slurp("streamelements/SEWidgetManager.hpp"));

	check(hpp.find("std::shared_ptr<SEStatePersistence>  m_") ==
		      std::string::npos &&
		      hpp.find("std::shared_ptr<SEStatePersistence> m_") ==
			      std::string::npos,
	      "SEWidgetManager owns SEStatePersistence -- it must hold it "
	      "weakly, because the container destroys statePersistence first "
	      "and that object borrows raw pointers to this manager");

	check(hpp.find("std::weak_ptr<SEStatePersistence>") !=
		      std::string::npos,
	      "SEWidgetManager no longer holds SEStatePersistence weakly -- "
	      "this invariant would then pass vacuously, and the deferred "
	      "saves would be back to reaching through the services bundle");
}

static void check_non_modal_dialogs_are_closed_by_their_owner()
{
	//
	// A non-modal dialog destroyed without emitting finished() used to
	// park the API handler's detached thread on future.wait() for the
	// life of the process, because the promise lived only in the finished
	// handler's capture. SEBrowserDialogManager holds it, so its
	// destructor has to both reject the dialog and satisfy the promise.
	//
	const std::string dtor = function_body(
		strip_line_comments(
			slurp("streamelements/SEBrowserDialogManager.cpp")),
		"SEBrowserDialogManager::~SEBrowserDialogManager");

	check(!dtor.empty(),
	      "SEBrowserDialogManager has no destructor -- the dialogs it owns "
	      "would ride into Qt teardown with a live CEF browser");

	check(dtor.find("reject()") != std::string::npos,
	      "~SEBrowserDialogManager does not reject() the dialogs still "
	      "open: their browsers and API handlers are then torn down from "
	      "inside ~QWidget");

	check(dtor.find("set_value") != std::string::npos,
	      "~SEBrowserDialogManager does not satisfy the promises of the "
	      "dialogs still open -- showNonModalDialog's detached thread "
	      "stays parked on future.wait() forever");

	//
	// And the disarm, without which the destructor's own reject() lets a
	// finished handler run and call set_value on a promise this
	// destructor has already satisfied -- std::future_error.
	//
	check(dtor.find("*m_alive = false") != std::string::npos,
	      "~SEBrowserDialogManager does not disarm the queued finished "
	      "handlers before rejecting, so one of them can double-satisfy a "
	      "promise");
}

//
// --- The auxiliary action invoker (CORE-757).
//
// SEApiMessageHandler::InvokeHandler used to be a file-static shared_ptr,
// built on first use and never released, because its only caller was a free
// function in SEUtils with nothing to hand it. That one pointer meant the
// services container's refcount could never reach zero -- with no widget,
// no dock and no dialog alive -- which is why ~SEMain had to empty the
// container by hand to let shutdown finish.
//
// It is a member of SEAuxiliaryControlsBuilder now, which the container
// owns, so it dies with everything else.
//
static void check_the_invoke_handler_is_not_immortal()
{
	const std::string handler = strip_line_comments(
		slurp("streamelements/SEApiMessageHandler.hpp"));

	check(handler.find("s_singleton") == std::string::npos,
	      "SEApiMessageHandler::InvokeHandler holds a file static again. "
	      "A never-released shared_ptr to a handler keeps the services "
	      "container alive for the life of the process, which is the leak "
	      "that forced a teardown step to empty the container by hand.");

	std::string src = strip_line_comments(
		slurp("streamelements/SEAuxiliaryControlsBuilder.hpp"));

	std::string flat;
	flat.reserve(src.size());

	for (std::size_t i = 0; i < src.size(); ++i) {
		if (!std::isspace(static_cast<unsigned char>(src[i])))
			flat += src[i];
	}

	//
	// Non-vacuity: the handler has to be owned somewhere, and this is the
	// only place. Without this the check above passes on a tree where the
	// handler was deleted outright.
	//
	check(flat.find("std::shared_ptr<SEApiMessageHandler::InvokeHandler>"
			"m_invokeHandler") != std::string::npos,
	      "SEAuxiliaryControlsBuilder no longer owns the InvokeHandler -- "
	      "find where it went before trusting the check above");
}

//
// --- The config is owned, and closed on purpose (CORE-757).
//
// SEConfig was a `new`d raw pointer behind GetInstance(), with a Destroy()
// that deleted it and an s_destroyed latch so a later GetInstance() could
// not resurrect it. 47 call sites reached it; 32 of them dereferenced the
// result without a null check, which is a crash on any path that runs after
// Destroy() -- and one does: SEStatePersistence::PersistState() is reached
// from SEWidgetManager's deferred saves, which drain in SEDrainEventQueue()
// on the line after Destroy() used to run.
//
// Owned now, and published in SEApiServices. Destroy() is gone, but both
// halves of what it did survive under a name that says so:
// CloseAndPreventFurtherReopens() flushes and closes while the filesystem
// and libobs are both known good, and latches so GetConfigLocked() cannot
// re-open the file afterwards. Unlike Destroy() it leaves the object alive
// and reading as defaults, so a late write is a no-op rather than a null
// dereference.
//
static void check_the_config_is_owned_and_closed_explicitly()
{
	const std::string hdr =
		strip_line_comments(slurp("streamelements/SEConfig.hpp"));

	check(hdr.find("s_instance") == std::string::npos &&
		      hdr.find("GetInstance") == std::string::npos,
	      "SEConfig is a singleton again -- it is owned by "
	      "SEMain and published in SEApiServices");

	check(hdr.find("CloseAndPreventFurtherReopens") != std::string::npos,
	      "SEConfig::CloseAndPreventFurtherReopens() is gone. Without "
	      "it the ini is flushed whenever the container happens to be "
	      "destroyed, which is later than the save wants to be");

	const std::string root =
		strip_line_comments(slurp("streamelements/SEMain.cpp"));

	check(root.find("m_config->CloseAndPreventFurtherReopens()") !=
		      std::string::npos,
	      "Shutdown() no longer closes the config explicitly");

	//
	// The flag is what stops GetConfigLocked() re-opening the file after the
	// final save -- the job s_destroyed used to do, now per instance.
	//
	const std::string src =
		strip_line_comments(slurp("streamelements/SEConfig.cpp"));

	const std::string getConfig =
		function_body(src, "SEConfig::GetConfigLocked()");

	check(!getConfig.empty(),
	      "cannot find SEConfig::GetConfigLocked -- this invariant needs "
	      "updating");

	check(getConfig.find("m_closed") != std::string::npos,
	      "SEConfig::GetConfigLocked() no longer checks m_closed, so a read "
	      "after CloseAndPreventFurtherReopens() re-opens the ini and "
	      "nothing ever closes it again");
}

//
// --- Only the destructor starts teardown (CORE-757).
//
// Shutdown() does what member destruction cannot: it orders the teardown.
// That makes it necessary, and it also makes it something no caller should
// be able to invoke -- a plug-in whose services have been released but
// whose root object is still standing is a state nothing else in the tree
// is written to survive. It was public with exactly one caller, its own
// destructor, which is the same looseness IsInitialized() had before it
// was removed.
//
static void check_only_the_destructor_starts_teardown()
{
	const std::string hdr =
		strip_line_comments(slurp("streamelements/SEMain.hpp"));

	const std::size_t decl = hdr.find("void Shutdown();");

	check(decl != std::string::npos,
	      "SEMain::Shutdown() is gone -- this invariant "
	      "needs updating");

	//
	// The nearest access specifier above the declaration is the one it
	// sits under.
	//
	const std::size_t pub = hdr.rfind("public:", decl);
	const std::size_t prot = hdr.rfind("protected:", decl);
	const std::size_t priv = hdr.rfind("private:", decl);

	check(priv != std::string::npos &&
		      (pub == std::string::npos || priv > pub) &&
		      (prot == std::string::npos || priv > prot),
	      "SEMain::Shutdown() is reachable from outside the "
	      "class again. Teardown is the destructor's job; nothing else "
	      "should be able to release the services and leave the root "
	      "standing");

	const std::string cpp =
		strip_line_comments(slurp("streamelements/SEMain.cpp"));

	const std::string dtor = function_body(cpp, "SEMain::~SEMain");

	check(dtor.find("Shutdown();") != std::string::npos,
	      "the root's destructor no longer calls Shutdown(), so the "
	      "ordered teardown never runs at all");
}

//
// --- The ini is closed before the event queue is drained (CORE-757).
//
// Both orders look harmless and one of them loses the user's layout. The
// drain removes the browser widget docks, and SEWidgetManager's deferred
// saves land on that same queue -- so a PersistState() running after the
// docks are gone writes the UI state back as "no docks", and the next
// start comes up without them. Closing the config first leaves it
// readable-but-defaulted, which turns those late writes into no-ops.
//
// The second half of this is the close that is NOT gated on
// m_initializeFinishedAndShutdownIsExpectedToRun: m_config and the crash
// handler that opens the ini through it are built before Initialize()'s
// obs_browser_init_panel()
// bail, so Shutdown() can return early having left the file open, and the
// crash handler being deliberately leaked means no destructor closes it.
//
static void check_the_config_is_closed_before_the_queue_is_drained()
{
	const std::string cpp =
		strip_line_comments(slurp("streamelements/SEMain.cpp"));

	const std::string shutdown =
		function_body(cpp, "void SEMain::Shutdown");

	check(!shutdown.empty(),
	      "cannot find SEMain::Shutdown -- this invariant "
	      "needs updating");

	const std::size_t close_at =
		shutdown.find("CloseAndPreventFurtherReopens()");
	const std::size_t drain_at = shutdown.find("SEDrainEventQueue()");

	check(close_at != std::string::npos,
	      "Shutdown() no longer closes the config");

	check(drain_at != std::string::npos,
	      "Shutdown() no longer drains the event queue -- this invariant "
	      "needs updating");

	check(close_at < drain_at,
	      "the config must be closed BEFORE the event queue is drained: "
	      "the drain removes the docks and runs SEWidgetManager's "
	      "deferred saves, so draining first persists a UI state with no "
	      "docks in it and the next start comes up empty");

	const std::string dtor = function_body(cpp, "SEMain::~SEMain");

	check(dtor.find("CloseAndPreventFurtherReopens()") != std::string::npos,
	      "the destructor must close the config too, ungated: Shutdown() "
	      "returns at its !m_initializeFinishedAndShutdownIsExpectedToRun "
	      "early-out on the obs_browser_init_panel() bail, by which point "
	      "the crash "
	      "handler has already opened the ini through it");
}

//
// --- No singletons, not just no root singleton (CORE-757).
//
// The root was the big one, but it was not the only one: SEConfig,
// SEPleaseWaitWindow, SENativeObsUIControlsManager and a file-local
// SourceDataManager were all static-instance-plus-accessor, and each one
// was reached from wherever it was wanted. They are owned and injected now.
//
// This is the check that keeps it that way, and it is deliberately blunt:
// no GetInstance anywhere under streamelements/, and no `s_instance`. A
// service is constructed by whoever owns it and handed to whoever needs it.
//
static void check_no_singletons_remain()
{
	const char *const dirs[] = {"/streamelements",
				    "/streamelements/SEUtils"};

	int scanned = 0;

	for (const char *const dir : dirs) {
		const std::string path = std::string(se_tests::kRepoRoot) + dir;

		std::error_code ec;
		std::filesystem::directory_iterator it(path, ec);

		check(!ec, (std::string("cannot read ") + dir +
			    " -- this invariant would then pass vacuously")
				   .c_str());

		for (std::filesystem::directory_iterator end;
		     it != end && !ec; it.increment(ec)) {
			const std::filesystem::path &p = it->path();
			const std::string ext = p.extension().string();

			if (ext != ".cpp" && ext != ".hpp" && ext != ".mm")
				continue;

			std::ifstream in(p.string());

			if (!in)
				continue;

			std::ostringstream buf;
			buf << in.rdbuf();

			const std::string src =
				strip_line_comments(buf.str());
			const std::string name = p.filename().string();

			++scanned;

			check(src.find("GetInstance") == std::string::npos,
			      (name + " has a GetInstance(). Construct it "
				      "where it belongs and hand it to the "
				      "things that need it -- SEApiServices "
				      "is how a host API consumer gets one.")
				     .c_str());

			check(src.find("s_instance") == std::string::npos,
			      (name + " has a static instance. That is the "
				      "half of a singleton that makes the "
				      "accessor look harmless to add back.")
				     .c_str());
		}
	}

	check(scanned > 100,
	      "scanned too few files -- this invariant would then pass "
	      "vacuously");
}

//
// --- There is no singleton (CORE-757).
//
// This was a ratchet. It counted SEMain::GetInstance()
// reaches and failed if the number grew: 291 of them when the work started,
// then 47, 14, 8, 4, 2, and now none. The root is created by the module
// entry point, which holds the only reference; everything else is handed
// what it needs.
//
// Two halves, and both matter. A GetInstance() needs a static instance to
// return, and a static instance is what makes adding a GetInstance() back
// look harmless -- so the absence of the accessor is checked together with
// the absence of the thing it would hand out.
//
// Whitespace-insensitive, which the ratchet was not: clang-format had
// wrapped one reach in SEBrowserWidget.cpp between the scope operator and
// GetInstance, so the literal search never saw it. It was real -- the
// shared cookie manager -- and it survived five rounds of counting.
//
static void check_the_root_is_not_a_singleton()
{
	const char *const dirs[] = {"/streamelements",
				    "/streamelements/SEUtils"};

	std::vector<std::string> files;

	for (const char *const dir : dirs) {
		const std::string path = std::string(se_tests::kRepoRoot) + dir;

		std::error_code ec;
		std::filesystem::directory_iterator it(path, ec);

		check(!ec, (std::string("cannot read ") + dir +
			    " -- this invariant would then pass vacuously")
				   .c_str());

		for (std::filesystem::directory_iterator end;
		     it != end && !ec; it.increment(ec)) {
			const std::string ext = it->path().extension().string();

			if (ext == ".cpp" || ext == ".hpp" || ext == ".mm")
				files.push_back(it->path().string());
		}
	}

	//
	// The plug-in entry point lives at the repo root rather than under
	// streamelements/, and it is the one place allowed to create the
	// root -- through Create(), which is checked for separately below.
	//
	files.push_back(std::string(se_tests::kRepoRoot) +
			"/obs-streamelements-core-plugin.cpp");

	check(files.size() > 100,
	      "scanned too few files -- this invariant would then pass "
	      "vacuously");

	//
	// Flattened, so that a reach wrapped across lines cannot hide. The
	// member names are spelled with "::" attached because that is what
	// whitespace removal leaves.
	//
	const char *const banned[] = {
		"SEMain::GetInstance(",
		"SEMain::IsInstanceAvailable(",
		"SEMain::Destroy(",
		"SEMain::Leak(",
	};

	int scanned = 0;

	for (const std::string &file : files) {
		std::ifstream in(file);

		if (!in)
			continue;

		std::ostringstream buf;
		buf << in.rdbuf();

		const std::string src = strip_line_comments(buf.str());

		std::string flat;
		flat.reserve(src.size());

		for (std::size_t i = 0; i < src.size(); ++i) {
			if (!std::isspace(static_cast<unsigned char>(src[i])))
				flat += src[i];
		}

		++scanned;

		for (const char *const needle : banned) {
			check(flat.find(needle) == std::string::npos,
			      (file + " reaches " + needle +
			       ") -- the root is not a singleton any more. Take "
			       "what you need as a constructor parameter, or "
			       "ask whoever constructs you to hand it to you.")
				      .c_str());
		}
	}

	check(scanned > 100,
	      "read too few files -- this invariant would then pass vacuously");

	//
	// And the other half: no static instance to hand out, and the one
	// sanctioned way to build the root still present. Without the second
	// check this file would pass on a tree where Create() had been
	// renamed and a new accessor added beside it.
	//
	const std::string root =
		strip_line_comments(slurp("streamelements/SEMain.hpp"));

	check(root.find("s_instance") == std::string::npos,
	      "SEMain holds a static instance again. That is "
	      "what a GetInstance() returns, and the 291 reaches this work "
	      "removed all existed because there was one.");

	check(root.find("static std::shared_ptr<SEMain> "
			"Create();") != std::string::npos,
	      "SEMain::Create() is gone -- find out what "
	      "replaced it before trusting the checks above");
}

static void check_nothing_but_the_manager_owns_the_services_container()
{
	//
	// Every ring this refactor removed had one shape: something the
	// container destroys held the container strongly. The structural guard
	// against them coming back is that exactly one place owns it -- SEMain,
	// the root -- and that every holder whose lifetime a service in the
	// container controls keeps a weak handle.
	//
	// Matching on the member spelling is what makes this safe to run
	// across the whole directory: constructor parameters in this tree are
	// named apiServices or services, never m_*, so a parameter cannot
	// trip it.
	//
	// This replaces a hand-maintained list of consumers. A new class that
	// takes the bundle and stores it strongly fails here without anyone
	// remembering to add it.
	//
	const std::string dir = std::string(se_tests::kRepoRoot) +
				"/streamelements";

	std::vector<std::string> owners;
	std::vector<std::string> weakHolders;
	int scanned = 0;

	std::error_code ec;
	std::filesystem::directory_iterator it(dir, ec);

	check(!ec, "cannot read streamelements/ -- this invariant would then "
		   "pass vacuously");

	std::vector<std::filesystem::path> files;

	for (std::filesystem::directory_iterator end;
	     it != end && !ec; it.increment(ec)) {
		files.push_back(it->path());
	}

	for (const std::filesystem::path &path : files) {
		const std::string ext = path.extension().string();

		if (ext != ".hpp" && ext != ".cpp")
			continue;

		std::ifstream in(path.string());

		if (!in)
			continue;

		std::ostringstream buf;
		buf << in.rdbuf();

		const std::string src = strip_line_comments(buf.str());
		const std::string name = path.filename().string();

		++scanned;

		if (src.find("std::shared_ptr<SEApiServices> m_") !=
		    std::string::npos)
			owners.push_back(name);

		if (src.find("std::weak_ptr<SEApiServices> m_") !=
		    std::string::npos)
			weakHolders.push_back(name);
	}

	check(scanned > 100,
	      "scanned too few files under streamelements/ -- this invariant "
	      "would then pass vacuously");

	for (const std::string &owner : owners) {
		check(owner == "SEMain.hpp",
		      (owner +
		       " owns SEApiServices strongly. Only the root may: a "
		       "class the container's own services destroy must hold "
		       "it weakly, or shutdown stalls on a ring that runs "
		       "through a destructor and never unwinds.")
			      .c_str());
	}

	check(owners.size() == 1,
	      "SEApiServices is not owned exactly once -- the root "
	      "(SEMain.hpp) must own it, and nothing else may");

	//
	// Non-vacuity, and the other half of the rule: the holders that were
	// converted have to still be holding it weakly.
	//
	const char *const holders[] = {"SEApiMessageHandlerBase.hpp",
				       "SEBrowserDialog.hpp",
				       "SEBrowserDialogManager.hpp",
				       "SENativeObsUIControlsManager.hpp",
				       "SEPopupWindowManager.hpp",
				       "SEWidgetManager.hpp",
				       "SEWorkerManager.hpp"};

	for (const char *const holder : holders) {
		check(std::find(weakHolders.begin(), weakHolders.end(),
				std::string(holder)) != weakHolders.end(),
		      (std::string(holder) +
		       " no longer holds SEApiServices weakly -- either the "
		       "edge went back to being strong under another name, or "
		       "the class stopped holding the bundle and this list "
		       "needs updating")
			      .c_str());
	}
}

static void check_api_handler_locks_the_services_once_per_dispatch()
{
	//
	// The bundle is held weakly, so somebody has to lock it. That
	// somebody is the dispatcher, once per call, before the handler
	// lookup -- not each of the two hundred handler bodies, and not an
	// operator->() that would lock two or three times per call and turn
	// a dead bundle into a null-field dereference instead of an early
	// return.
	//
	//
	// The dispatcher is the base half; the handler bodies that must not
	// reach around it are the derived half. Both are read below.
	//
	const std::string src = strip_line_comments(
		slurp("streamelements/SEApiMessageHandlerBase.cpp"));

	const std::string bodies = strip_line_comments(
		slurp("streamelements/SEApiMessageHandler.cpp"));

	//
	// Flattened, because the reach used to wrap across as many as four
	// lines and a wrapped one must not slip through. Both halves of the
	// split handler go into the same flattened buffer: the ban is on the
	// shape, wherever it appears.
	//
	std::string flat;
	flat.reserve(src.size() + bodies.size());

	for (std::size_t i = 0; i < src.size(); ++i) {
		if (!std::isspace(static_cast<unsigned char>(src[i])))
			flat += src[i];
	}

	for (std::size_t i = 0; i < bodies.size(); ++i) {
		if (!std::isspace(static_cast<unsigned char>(bodies[i])))
			flat += bodies[i];
	}

	//
	// Reading a service through self is what is banned, not mentioning
	// the member: the two dispatch sites legitimately lock it, and one of
	// them does so through context->self.
	//
	check(flat.find("self->m_services->") == std::string::npos,
	      "a handler body in the API handler sources reads a service "
	      "through self->m_services -- handlers take the locked bundle as "
	      "their apiServices parameter");

	const std::string dispatch = function_body(
		src, "SEApiMessageHandlerBase::InvokeApiCallHandlerAsync");

	check(!dispatch.empty(),
	      "InvokeApiCallHandlerAsync not found -- this invariant cannot "
	      "check where the bundle is locked");

	check(dispatch.find("m_services.lock()") != std::string::npos,
	      "InvokeApiCallHandlerAsync does not lock the services bundle -- "
	      "it has to, once, before dispatching, and bail with a null "
	      "result if it cannot");

	//
	// And it must answer the caller on that path: returning silently
	// leaves the page's promise pending for the life of the process.
	//
	const std::size_t lock_at = dispatch.find("m_services.lock()");
	const std::size_t callback_at = dispatch.find("result_callback", lock_at);
	const std::size_t handler_at = dispatch.find("m_apiCallHandlers", lock_at);

	check(callback_at != std::string::npos &&
		      (handler_at == std::string::npos ||
		       callback_at < handler_at),
	      "InvokeApiCallHandlerAsync does not answer the caller when the "
	      "bundle cannot be locked -- the page's promise would never "
	      "settle");
}

static void check_api_handler_takes_its_services_by_injection()
{
	//
	// The handler's two hundred methods reach their services through the
	// injected SEApiServices bundle. The reach they used to make wrapped
	// across as many as four lines, so flatten the file before looking for
	// it.
	//
	std::string src = strip_line_comments(
		slurp("streamelements/SEApiMessageHandler.cpp"));

	std::string flat;
	flat.reserve(src.size());

	for (std::size_t i = 0; i < src.size(); ++i) {
		if (!std::isspace(static_cast<unsigned char>(src[i])))
			flat += src[i];
	}

	//
	// GetRazerWyvrnManager is deliberately absent: it is fetched by a
	// file-local helper that has no object to be injected into, and that
	// helper documents why. Everything else must come from the bundle.
	//
	//
	// Not all of these are services: PersistState and the
	// user-interface-state pair moved onto SEStatePersistence, which the
	// handler reaches through the container like any other service.
	//
	const char *const services[] = {"PersistState",
					"SerializeUserInterfaceState",
					"DeserializeUserInterfaceState",
					"GetObsSceneManager",
					"GetMenuManager",
					"GetWidgetManager",
					"GetOutputManager",
					"GetVideoCompositionManager",
					"GetAudioCompositionManager",
					"GetSharedVideoCompositionManager",
					"GetNativeOBSControlsManager",
					"GetOutputSettingsManager",
					"GetHotkeyManager",
					"GetBackupManager",
					"GetWebsocketApiServer",
					"GetBandwidthTestManager",
					"GetExternalSceneDataProviderManager",
					"GetProfilesManager",
					"GetWorkerManager",
					"GetAnalyticsEventsManager",
					"GetHttpClient",
					"DeserializeStatusBarTemporaryMessage",
					"DeserializePopupWindow",
					"DeserializeModalDialog",
					"DeserializeNonModalDialog",
					"SerializeAllNonModalDialogs",
					"DeserializeCloseNonModalDialogsByIds",
					"DeserializeFocusNonModalDialogById",
					"DeserializeNonModalDialogDimensionsById",
					"Reset",
					"DeleteCookies"};

	for (const char *const service : services) {
		const std::string reach =
			std::string("SEMain::GetInstance()->") + service;

		const std::string message =
			std::string("SEApiMessageHandler.cpp fetches ") +
			service +
			"() from the singleton -- it is in the injected "
			"SEApiServices bundle, so use m_services (or "
			"self->m_services inside a handler body)";

		check(flat.find(reach) == std::string::npos, message.c_str());
	}

	//
	// And the bundle has to actually be used, or the check above passes
	// for the wrong reason.
	//
	check(flat.find("apiServices->obsSceneManager") != std::string::npos,
	      "SEApiMessageHandler.cpp no longer uses the injected services "
	      "bundle -- this invariant would then pass vacuously");
}

static void check_api_services_container_is_not_emptied_at_teardown()
{
	//
	// The inverse of the invariant that used to live here. While the rings
	// were real, ~SEMain emptied the container and that one statement was
	// the only reason shutdown completed. Every back-edge into the
	// container is weak now, so the statement is gone and must stay gone:
	// an owner reaching in to end other objects' lifetimes is exactly what
	// this refactor removed, and putting it back would hide the next
	// missing weak edge instead of fixing it.
	//
	const std::string src =
		strip_line_comments(slurp("streamelements/SEMain.cpp"));

	const std::string dtor = function_body(src, "SEMain::~SEMain");

	check(!dtor.empty(),
	      "cannot find SEMain's destructor -- this invariant "
	      "needs updating");

	check(dtor.find("*m_apiServices = SEApiServices()") ==
		      std::string::npos,
	      "SEMain's destructor empties m_apiServices again. "
	      "If shutdown hangs, a holder that one of the container's "
	      "services destroys is holding the container strongly -- make "
	      "that edge weak instead of adding a teardown step");

	//
	// And in Shutdown(), which is where the container is released now.
	// Releasing this object's own handle is not the same statement --
	// see the comment there -- but the forbidden one would be just as
	// wrong a function earlier, so check both rather than leave it
	// somewhere to move to.
	//
	const std::string shutdown =
		function_body(src, "void SEMain::Shutdown()");

	check(!shutdown.empty(),
	      "cannot find SEMain::Shutdown() -- this invariant "
	      "needs updating");

	check(shutdown.find("*m_apiServices = SEApiServices()") ==
		      std::string::npos,
	      "Shutdown() empties the services container. Releasing the "
	      "root's own handle is fine and is what the last line does; "
	      "reaching in to drop handles other objects still hold is the "
	      "teardown step this refactor removed -- if shutdown hangs, find "
	      "the strong back-edge instead");
}

//
// --- The services are released at the end of Shutdown() (CORE-757) ------
//
// Shutdown() releases the root handle on every service and then, as its
// final statement, the container that holds the second handle on each. Only
// after that is "has this service outlived the plug-in?" a question with a
// true answer, which is why the audit is the line after it.
//
// Left to member destruction instead, the services would outlive Shutdown()
// by an unknowable amount -- the audit could then only run from
// obs_module_unload, where it cannot tell a service released on time from
// one released while the root was being destroyed.
//
// The order is the whole invariant: watch, release, report.
//
static void check_the_services_are_released_at_the_end_of_shutdown()
{
	const std::string src =
		strip_line_comments(slurp("streamelements/SEMain.cpp"));

	const std::string shutdown =
		function_body(src, "void SEMain::Shutdown()");

	check(!shutdown.empty(),
	      "cannot find SEMain::Shutdown() -- this invariant "
	      "needs updating (CORE-757)");

	const auto watch = shutdown.find("WatchServicesForTeardownAudit()");
	const auto release = shutdown.find("m_apiServices = nullptr");
	const auto report =
		shutdown.find("SEReportServicesOutlivingTeardown()");

	check(watch != std::string::npos,
	      "Shutdown() no longer takes the weak handles, so the audit has "
	      "nothing to report on (CORE-757)");

	check(release != std::string::npos,
	      "Shutdown() no longer releases the services container, so the "
	      "services outlive it by however long the root happens to live "
	      "and the audit below cannot mean what it says (CORE-757)");

	check(report != std::string::npos,
	      "nothing reports which services outlived teardown. The weak "
	      "handles are taken and never looked at (CORE-757)");

	check(watch < release && release < report,
	      "Shutdown() must watch, then release the container, then "
	      "report. Reporting before the release names every service as a "
	      "survivor; releasing before the watch leaves nothing to watch "
	      "(CORE-757)");

	//
	// The report has to be the end of it. A step added afterwards that
	// released anything else would be outside what the audit can see.
	//
	const std::string tail = shutdown.substr(report);

	check(tail.find(";") != std::string::npos,
	      "unexpected shape at the end of Shutdown() -- this invariant "
	      "needs updating (CORE-757)");

	const std::string after = tail.substr(tail.find(";") + 1);

	std::string rest;
	for (std::size_t i = 0; i < after.size(); ++i) {
		if (!std::isspace(static_cast<unsigned char>(after[i])))
			rest += after[i];
	}

	check(rest == "}",
	      "SEReportServicesOutlivingTeardown() is no longer the last "
	      "statement of Shutdown(). Anything after it is teardown the "
	      "audit cannot see (CORE-757)");

	//
	// And obs_module_unload must not report as well: two reports of the
	// same thing is how the second one stops being read.
	//
	const std::string plugin =
		strip_line_comments(slurp("obs-streamelements-core-plugin.cpp"));

	check(plugin.find("SEReportServicesOutlivingTeardown()") ==
		      std::string::npos,
	      "obs_module_unload reports the teardown audit again. Shutdown() "
	      "already did, from a point that can tell a service released on "
	      "time from one released during destruction (CORE-757)");
}

static void check_api_services_is_a_container_and_nothing_else()
{
	//
	// No methods, no accessors, no policy: a consumer takes the one or two
	// members it needs, and a container with behaviour on it would grow
	// into the singleton this refactor is removing.
	//
	const std::string src =
		strip_line_comments(slurp("streamelements/SEApiServices.hpp"));

	const std::string body = function_body(src, "struct SEApiServices");

	check(!body.empty(),
	      "cannot find struct SEApiServices -- this invariant needs "
	      "updating");

	check(body.find('(') == std::string::npos,
	      "SEApiServices has something callable in it -- it is a container "
	      "of shared_ptr members, and anything else belongs on the service "
	      "that owns the behaviour");
}

static void check_crash_path_filesystem_calls_never_throw()
{
	const char *files[] = {
		"streamelements/SECrashContext.cpp",
		"streamelements/SECrashHandler.cpp",
		"streamelements/SESentryCrashHandler.cpp",
		"streamelements/SESentryCrashHandler.mm",
		"streamelements/SEBugSplatCrashHandler.cpp",
		"streamelements/SEBugSplatCrashHandler.mm",
		"streamelements/SEWerModule.cpp",
		"streamelements/SECrashConsentDialog.cpp",
		"streamelements/SECrashConsentDialog.mm",
	};

	// Operations whose default overload reports failure by throwing.
	const char *throwingOps[] = {
		"is_directory",
		"is_regular_file",
		"is_symlink",
		"exists",
		"file_size",
		"status",
		"symlink_status",
		"remove",
		"remove_all",
		"create_directory",
		"create_directories",
		"copy",
		"copy_file",
		"rename",
		"last_write_time",
		"absolute",
		"canonical",
		"weakly_canonical",
		"temp_directory_path",
		"space",
		"equivalent",
		"hard_link_count",
		"resize_file",
		"permissions",
		"read_symlink",
		"relative",
		"proximate",
		"directory_iterator",
		"recursive_directory_iterator",
	};

	// directory_entry queries whose zero-argument form throws.
	const char *entryQueries[] = {
		"is_directory",   "is_regular_file", "is_symlink",
		"exists",         "file_size",       "status",
		"symlink_status", "last_write_time",
	};

	const std::string ns = "std::filesystem::";

	for (const char *relpath : files) {
		const std::string code = strip_line_comments(slurp(relpath));

		// Plain find() rather than regexes over whole files: MSVC's
		// std::regex made this one check cost ~90 s. A file that never
		// mentions std::filesystem has nothing to check -- and skipping
		// it also keeps the member-query check below from flagging
		// unrelated types' .exists().
		if (code.find("filesystem") == std::string::npos)
			continue;

		const std::string where = std::string("crash path: ") + relpath;

		std::vector<std::string> errorCodes;
		for (auto p : find_all(code, "std::error_code")) {
			std::size_t i = p + std::strlen("std::error_code");
			while (i < code.size() && is_space(code[i]))
				++i;
			const std::size_t b = i;
			while (i < code.size() && is_ident_char(code[i]))
				++i;
			if (i > b)
				errorCodes.push_back(code.substr(b, i - b));
		}

		for (auto p : find_all(code, ns)) {
			std::size_t i = p + ns.size();
			const std::size_t b = i;
			while (i < code.size() && is_ident_char(code[i]))
				++i;
			const std::string name = code.substr(b, i - b);

			bool throwing = false;
			for (const char *op : throwingOps)
				if (name == op)
					throwing = true;
			if (!throwing)
				continue;

			const bool isIterator =
				name == "directory_iterator" ||
				name == "recursive_directory_iterator";

			while (i < code.size() && is_space(code[i]))
				++i;

			// `recursive_directory_iterator walk(` names a variable.
			std::string var;
			if (isIterator) {
				const std::size_t vb = i;
				while (i < code.size() &&
				       is_ident_char(code[i]))
					++i;
				var = code.substr(vb, i - vb);
				while (i < code.size() && is_space(code[i]))
					++i;
			}

			// A type mention or default construction, not a call.
			if (i >= code.size() || code[i] != '(')
				continue;

			if (isIterator && var.empty()) {
				std::size_t k = p;
				while (k > 0 && is_space(code[k - 1]))
					--k;
				const bool rangeFor =
					k >= 1 && code[k - 1] == ':' &&
					(k < 2 || code[k - 2] != ':');

				check(!rangeFor,
				      (where +
				       " iterates a directory with a "
				       "range-for; its operator++ throws -- "
				       "advance with increment(ec) instead "
				       "(CORE-1714)")
					      .c_str());
			}

			bool passesErrorCode = false;
			for (const auto &arg : top_level_args(code, i))
				for (const auto &ec : errorCodes)
					if (trim(arg) == ec)
						passesErrorCode = true;

			check(passesErrorCode,
			      (where + " calls 'std::filesystem::" + name +
			       "(...)' without an std::error_code, so a "
			       "filesystem error throws inside the crash handler "
			       "(CORE-1714)")
				      .c_str());

			if (var.empty())
				continue;

			// A named iterator must advance with increment(ec).
			for (auto q : find_all(code, var)) {
				const std::size_t e = q + var.size();
				if ((q > 0 && is_ident_char(code[q - 1])) ||
				    (e < code.size() && is_ident_char(code[e])))
					continue;

				std::size_t a = q;
				while (a > 0 && is_space(code[a - 1]))
					--a;
				std::size_t z = e;
				while (z < code.size() && is_space(code[z]))
					++z;

				const bool pre = a >= 2 &&
						 code.compare(a - 2, 2, "++") ==
							 0;
				const bool post = z + 2 <= code.size() &&
						  code.compare(z, 2, "++") == 0;

				check(!pre && !post,
				      (where +
				       " advances directory iterator '" + var +
				       "' with ++, which throws -- use "
				       "increment(ec) (CORE-1714)")
					      .c_str());
			}
		}

		// entry.is_directory() and friends, called with no arguments.
		for (const char *query : entryQueries) {
			const std::string call = std::string(query) + "(";
			for (auto p : find_all(code, call)) {
				if (p > 0 && is_ident_char(code[p - 1]))
					continue; // the tail of a longer name

				std::size_t a = p;
				while (a > 0 && is_space(code[a - 1]))
					--a;
				if (a == 0 || code[a - 1] != '.')
					continue; // not a member call

				std::size_t z = p + call.size();
				while (z < code.size() && is_space(code[z]))
					++z;

				check(z >= code.size() || code[z] != ')',
				      (where + " calls ." + query +
				       "() with no arguments, which throws -- "
				       "pass an std::error_code (CORE-1714)")
					      .c_str());
			}
		}
	}

	// Not vacuous: the profile walk this guards must still exist.
	const std::string context = strip_line_comments(
		slurp("streamelements/SECrashContext.cpp"));
	check(context.find("directory_iterator") != std::string::npos,
	      "crash path: SECrashContext.cpp no longer walks a "
	      "directory -- has the profile walk moved? Point this invariant "
	      "at it (CORE-1714)");
}

// --- CORE-1601: every CefParseJSON result must be null-checked before it is
// dereferenced.
//
// CefParseJSON returns nullptr for anything it cannot parse
// (deps/cef-stub/cef_value_json.cpp), and CefRefPtr is std::shared_ptr in this
// codebase, so calling through the result is a hard dereference of null.
//
// Scope, stated plainly so this does not become the next check_c5: the scan
// below sees a dereference IN THE SAME FUNCTION as the parse. It cannot
// follow a value handed to a callee that dereferences it, so the two sites
// of that shape are asserted by name afterwards. Both halves were confirmed
// by reintroducing each bug and watching this test fail.
//
// check_c5_cefparsejson_null_guarded() above already claimed to cover this, but
// it reads one variable in one file. That is why RestoreState shipped with the
// bug anyway: it dereferenced the result one line BEFORE its guard, in a file
// nothing was watching, and crashed every launch for any user whose persisted
// state had been corrupted. This scans every production .cpp instead, so the
// pattern cannot reappear somewhere unwatched.
static void check_cefparsejson_results_are_guarded_everywhere()
{
	namespace fs = std::filesystem;

	const fs::path root = fs::path(se_tests::kRepoRoot) / "streamelements";

	std::size_t scanned = 0;
	std::size_t guarded_sites = 0;

	for (const auto &entry : fs::recursive_directory_iterator(root)) {
		if (!entry.is_regular_file())
			continue;

		const fs::path path = entry.path();
		if (path.extension() != ".cpp")
			continue;

		// Vendored third-party, including CefParseJSON's own definition.
		if (path.string().find("deps") != std::string::npos)
			continue;

		std::ifstream in(path);
		std::stringstream ss;
		ss << in.rdbuf();

		// Comments are stripped first. They would otherwise sit
		// between the parse and the use and push the dereference
		// past the window below, so the check would skip the site
		// silently -- which is exactly how a regression gate stops
		// being one. Found by deleting the guard while leaving its
		// comment in place and watching this test still pass.
		const std::string src = strip_line_comments(ss.str());

		++scanned;

		// std::regex over every production source costs seconds; a
		// plain substring test first keeps this check in the
		// milliseconds the rest of the file runs in.
		if (src.find("CefParseJSON") == std::string::npos)
			continue;

		for (std::size_t call = src.find("CefParseJSON");
		     call != std::string::npos;
		     call = src.find("CefParseJSON", call + 1)) {
			const std::size_t from = call > 160 ? call - 160 : 0;
			const std::string before =
				src.substr(from, call - from);

			// Bind the call to the variable it is assigned to.
			//
			// Done by hand rather than with a `$`-anchored regex,
			// because MSVC's std::regex matches `$` at every line
			// end rather than only at end of input. An anchored
			// pattern therefore bound the call to whichever earlier
			// line happened to end in `=` - which is a real shape
			// here, e.g. `CefRefPtr<CefListValue> callArgs =` - and
			// reported a false violation against an unrelated
			// variable.
			const std::size_t eq =
				before.find_last_not_of(" \t\r\n");
			if (eq == std::string::npos || eq == 0 ||
			    before[eq] != '=')
				continue; // not bound to a named variable

			// `==`, `!=`, `>=` and friends are comparisons.
			const char prev = before[eq - 1];
			if (prev == '=' || prev == '!' || prev == '<' ||
			    prev == '>' || prev == '+' || prev == '-' ||
			    prev == '*' || prev == '/' || prev == '%' ||
			    prev == '&' || prev == '|' || prev == '^')
				continue;

			const std::size_t idEnd =
				before.find_last_not_of(" \t\r\n", eq - 1);
			if (idEnd == std::string::npos)
				continue;

			std::size_t idBegin = idEnd + 1;
			while (idBegin > 0) {
				const unsigned char c =
					static_cast<unsigned char>(
						before[idBegin - 1]);
				if (!std::isalnum(c) && c != '_')
					break;
				--idBegin;
			}

			if (idBegin > idEnd)
				continue;

			const std::string var =
				before.substr(idBegin, idEnd - idBegin + 1);

			// Far enough to reach the guard and the first use; a
			// site that defers use beyond this is not the shape
			// this invariant is about.
			const std::string window = src.substr(call, 600);

			const std::size_t deref = window.find(var + "->");
			if (deref == std::string::npos)
				continue;

			// Every null-test shape this codebase actually uses.
			const std::string forms[] = {
				"!" + var + ".get()", "!" + var + " ",
				"!" + var + ")",      var + ".get() &&",
				var + " &&",          var + " != nullptr",
				var + " == nullptr",  var + ".get() ==",
				var + ".get() !=",
			};

			std::size_t guard = std::string::npos;
			for (const std::string &form : forms) {
				const std::size_t at = window.find(form);
				if (at < guard)
					guard = at;
			}

			if (guard == std::string::npos || guard > deref) {
				const std::string msg =
					"CORE-1601: " +
					path.filename().string() +
					": CefParseJSON result '" + var +
					"' is dereferenced before it is null-checked";
				check(false, msg.c_str());
			} else {
				++guarded_sites;
			}
		}
	}

	// Guards against the scan silently covering nothing - a wrong root path
	// or a regex that stopped matching would otherwise read as a pass.
	check(scanned > 10,
	      "CORE-1601: expected to scan the production sources for CefParseJSON");
	check(guarded_sites >= 3,
	      "CORE-1601: expected the known guarded CefParseJSON dereferences to be found");

	// The two sites that hand the parsed value to an overload which
	// dereferences it, rather than dereferencing it here. The scan above
	// cannot see across that call, so they are named.
	const struct {
		const char *file;
		const char *callee;
	} handedOn[] = {
		{"streamelements/SEBrowserWidgetManager.cpp",
		 "DeserializeNotificationBar"},
		{"streamelements/SEWidgetManager.cpp",
		 "DeserializeDockingWidgets"},
	};

	for (const auto &site : handedOn) {
		const std::string src = slurp(site.file);

		const std::regex guarded(
			std::string(
				R"(CefParseJSON[\s\S]{0,300}?if\s*\(\s*!root\.get\(\)[\s\S]{0,200}?)") +
			site.callee + R"(\s*\(\s*root\s*\))");

		const std::string msg =
			std::string("CORE-1601: ") + site.file +
			": the CefParseJSON result must be null-checked before it is handed to " +
			site.callee;

		check(count_matches(src, guarded) >= 1, msg.c_str());
	}
}

//
// --- Every published service is watched at teardown (CORE-757).
//
// WatchServicesForTeardownAudit() takes a weak handle on each service so
// that SEReportServicesOutlivingTeardown() can name the ones still alive
// once the plug-in is gone. The value of that depends entirely on the list
// being complete: a service nobody watches is exactly the one that goes
// missing quietly, which is the failure the audit exists to catch.
//
// So the list is checked against SEApiServices rather than maintained by
// hand. Adding a service to the container and forgetting the audit fails
// here.
//
static void check_every_published_service_is_watched_at_teardown()
{
	std::string hdr = strip_line_comments(
		slurp("streamelements/SEApiServices.hpp"));

	//
	// A declaration can wrap, so flatten first: the long ones read
	// "std::shared_ptr<SEExternalSceneDataProviderManager>" on one line
	// and the field name on the next.
	//
	std::string flat;
	flat.reserve(hdr.size());

	for (std::size_t i = 0; i < hdr.size(); ++i) {
		if (!std::isspace(static_cast<unsigned char>(hdr[i])))
			flat += hdr[i];
	}

	const std::string body = function_body(
		strip_line_comments(slurp("streamelements/SEMain.cpp")),
		"void SEMain::WatchServicesForTeardownAudit");

	check(!body.empty(),
	      "cannot find WatchServicesForTeardownAudit -- this invariant "
	      "needs updating");

	const std::string decl = "std::shared_ptr<";

	std::size_t found = 0;
	bool sawConfig = false;

	for (std::size_t at = flat.find(decl); at != std::string::npos;
	     at = flat.find(decl, at + 1)) {
		const std::size_t close = flat.find('>', at + decl.size());

		if (close == std::string::npos)
			break;

		const std::size_t semi = flat.find(';', close);

		if (semi == std::string::npos)
			break;

		const std::string field =
			flat.substr(close + 1, semi - close - 1);

		if (field.empty())
			continue;

		++found;

		//
		// The three the crash handler holds. It is never deleted, so
		// these are alive after teardown on every clean run and have
		// to be classified as expected rather than warned about --
		// an audit that cries wolf every shutdown is one nobody
		// reads. They are still watched, because "held by the crash
		// handler and nothing else" is the thing worth confirming.
		//
		const bool keptByCrashHandler =
			field == "config" ||
			field == "performanceHistoryTracker" ||
			field == "analyticsEventsManager";

		if (field == "config")
			sawConfig = true;

		const std::string plain = "SE_WATCH(" + field + ")";
		const std::string kept = "SE_WATCH_KEPT(" + field + ")";

		if (keptByCrashHandler) {
			const std::string msg =
				std::string("the crash handler holds ") +
				field +
				" and is never deleted, so it must be "
				"SE_WATCH_KEPT and not SE_WATCH -- otherwise "
				"every clean shutdown logs a warning";

			check(body.find(kept) != std::string::npos,
			      msg.c_str());

			check(body.find(plain) == std::string::npos,
			      msg.c_str());

			continue;
		}

		const std::string msg =
			std::string("SEApiServices publishes ") + field +
			" but WatchServicesForTeardownAudit() does not watch "
			"it, so nothing would report it outliving shutdown";

		check(body.find(plain) != std::string::npos, msg.c_str());

		//
		// And it must not be quietly reclassified as expected.
		//
		const std::string msg2 =
			std::string("SEApiServices publishes ") + field +
			" and it is marked SE_WATCH_KEPT, which means a leak "
			"of it would be logged as expected rather than as a "
			"warning. Only what the crash handler holds belongs "
			"in that list";

		check(body.find(kept) == std::string::npos, msg2.c_str());
	}

	//
	// Non-vacuity: the scan has to have found the fields at all.
	//
	check(found >= 30,
	      "found fewer than 30 published services in SEApiServices.hpp, "
	      "so the declaration scan has stopped matching and every check "
	      "above passed for free");

	check(sawConfig,
	      "the config field is gone from SEApiServices, so the exemption "
	      "above is stale");
}

//
// --- SESignalHandlerData's composition handle is per-path (CORE-757).
//
// It holds the composition manager strongly when SEObsSceneManager created
// it and weakly when SEVideoComposition did, and the difference is not a
// style choice either way:
//
//   - strong on the scene-manager path, because this object is refcounted
//     and a callback can hold a reference past ~SEObsSceneManager. The
//     scene manager is the only other holder, so a weak handle made that
//     window a failed lock and an event that went nowhere.
//
//   - weak on the composition path, because the composition manager owns
//     the composition which owns this. Strong there is a ring, and the
//     whole composition manager would leak.
//
// Both halves have been wrong in this file before: the comment claimed
// strong while every path was weak. Making it unconditionally strong is the
// obvious "fix" and is the ring, so the discriminator is what gets pinned.
//
static void check_signal_handler_data_holds_the_composition_per_path()
{
	const std::string hdr = strip_line_comments(
		slurp("streamelements/SEObsSceneManager.hpp"));

	std::string flat;
	flat.reserve(hdr.size());

	for (std::size_t i = 0; i < hdr.size(); ++i) {
		if (!std::isspace(static_cast<unsigned char>(hdr[i])))
			flat += hdr[i];
	}

	check(flat.find("std::weak_ptr<SEVideoCompositionManager>"
			"m_videoCompositionManager;") != std::string::npos,
	      "SESignalHandlerData no longer keeps a weak handle on the "
	      "composition manager. SEVideoComposition creates one of these "
	      "and the manager owns the composition, so that path has to stay "
	      "weak or the manager leaks");

	check(flat.find("std::shared_ptr<SEVideoCompositionManager>"
			"m_videoCompositionManagerStrong;") !=
		      std::string::npos,
	      "SESignalHandlerData no longer keeps a strong handle for the "
	      "scene-manager path, so a callback outliving "
	      "~SEObsSceneManager is back to a failed lock");

	//
	// Once per constructor, and the condition is the point: the strong
	// handle is taken only when a scene manager created this.
	//
	const std::string guarded =
		"m_videoCompositionManagerStrong(obsSceneManager.expired()?"
		"nullptr:videoCompositionManager.lock())";

	std::size_t guards = 0;

	for (std::size_t at = flat.find(guarded); at != std::string::npos;
	     at = flat.find(guarded, at + guarded.size()))
		++guards;

	check(guards == 2,
	      "the strong composition handle is no longer guarded on "
	      "obsSceneManager in both constructors. Unconditionally strong "
	      "is a ring: the composition manager owns the composition that "
	      "owns this object. An empty weak_ptr reads as expired, which is "
	      "what makes expired() the test for which path built this");

	check(flat.find("if(m_videoCompositionManagerStrong)"
			"returnm_videoCompositionManagerStrong;") !=
		      std::string::npos,
	      "VideoCompositionManager() no longer prefers the strong handle, "
	      "so the scene-manager path gets the weak one anyway and the "
	      "second member buys nothing");
}

//
// --- The data-driven scans do not call os_file_exists (CORE-757).
//
// os_file_exists("") leaks one allocation per call, inside libobs:
// os_utf8_to_wcs_ptr() always bmalloc()s its output and then returns the
// LENGTH of the conversion, which is zero for an empty string, so
// os_file_exists() reads that as failure and returns before its own bfree().
//
// Measured, not deduced: one queryUserEnvironmentBackupReferencedFiles call
// leaked exactly 37 allocations, five runs in a row, and bisecting it gave
// os_file_exists over the collection's real strings at 600 per 200 passes
// against 0 for the same traversal without the call and 0 for the idle
// control. Three empty strings in each of fourteen collections.
//
// So the two files that ask this question about strings out of a scene
// collection or a WYVRN config go through FileExists(), which answers the
// empty case itself. Paths built in code are not the problem, but they use
// it too, so that there is no "why not this one" to wonder about.
//
static void check_data_driven_scans_do_not_call_os_file_exists()
{
	const char *files[] = {
		"streamelements/SEBackupManager.cpp",
		"streamelements/SERazerWyvrnManager.cpp",
	};

	for (const char *relpath : files) {
		const std::string src =
			strip_line_comments(slurp(relpath));

		const std::string msg =
			std::string(relpath) +
			" calls os_file_exists directly. It walks strings that "
			"come from a scene collection or a WYVRN config, and "
			"os_file_exists leaks one allocation for every empty "
			"one -- use FileExists() from SEPathUtils instead";

		check(src.find("os_file_exists(") == std::string::npos,
		      msg.c_str());
	}

	//
	// And the helper still has to be the thing that handles it.
	//
	const std::string impl = function_body(
		strip_line_comments(
			slurp("streamelements/SEUtils/SEPathUtils.cpp")),
		"bool FileExists");

	check(!impl.empty(),
	      "cannot find FileExists in SEPathUtils.cpp -- this invariant "
	      "needs updating");

	check(impl.find("path.empty()") != std::string::npos,
	      "FileExists no longer short-circuits an empty path, which is "
	      "the entire reason it exists");

	check(impl.find("os_file_exists(") != std::string::npos,
	      "FileExists no longer calls os_file_exists, so it is answering "
	      "the question some other way than intended");
}

//
// --- The scene manager drains outside its own mutex (CORE-757) ----------
//
// ~SEObsSceneManager used to take m_mutex as its first statement and still
// hold it through CleanObsSceneSignals() and Wait(), which drain
// SESignalHandlerData's task queue -- on that queue's own thread. Waiting
// for a queue to drain while holding a lock its tasks might take is a
// deadlock, and CORE-757 carries a three-variant demonstration of this
// exact shape. It did not hang only because both EnqueueAsyncTask() sites
// enqueue lambdas that call file-static dispatch functions which happen not
// to touch m_mutex.
//
// Brace-depth tracking rather than positions, which is the difference
// between checking the fix and checking its shape: a guard declared in a
// narrower scope is fine once that scope has closed, and a guard anywhere
// still open when a drain runs is the bug -- including one sitting a few
// lines above the drain inside the same block, which a "locks come last"
// rule reports as clean.
//
static void check_the_scene_manager_drains_outside_its_mutex()
{
	const std::string body = function_body(
		strip_line_comments(
			slurp("streamelements/SEObsSceneManager.cpp")),
		"SEObsSceneManager::~SEObsSceneManager");

	check(!body.empty(),
	      "scene manager teardown: ~SEObsSceneManager not found -- this "
	      "invariant needs updating (CORE-757)");

	// Depths at which a lock still in scope was declared.
	std::vector<int> openLocks;

	int depth = 0;
	bool sawLock = false;
	bool sawDrain = false;
	bool drainUnderLock = false;

	for (std::size_t i = 0; i < body.size();) {
		if (body[i] == '{') {
			++depth;
			++i;
			continue;
		}

		if (body[i] == '}') {
			--depth;

			// Everything declared deeper than this has just gone
			// out of scope, which is what releases it.
			while (openLocks.size() && openLocks.back() > depth)
				openLocks.pop_back();

			++i;
			continue;
		}

		const char *lock = "lock_guard";
		const char *alt = "unique_lock";

		if (!body.compare(i, std::strlen(lock), lock) ||
		    !body.compare(i, std::strlen(alt), alt)) {
			openLocks.push_back(depth);
			sawLock = true;
			i += std::strlen(lock);
			continue;
		}

		const char *clean = "CleanObsSceneSignals()";
		const char *wait = "->Wait()";

		if (!body.compare(i, std::strlen(clean), clean) ||
		    !body.compare(i, std::strlen(wait), wait)) {
			sawDrain = true;

			if (openLocks.size())
				drainUnderLock = true;

			i += std::strlen(wait);
			continue;
		}

		++i;
	}

	check(sawLock,
	      "scene manager teardown: no lock found in ~SEObsSceneManager -- "
	      "this invariant needs updating (CORE-757)");

	check(sawDrain,
	      "scene manager teardown: no drain found in "
	      "~SEObsSceneManager -- this invariant needs updating "
	      "(CORE-757)");

	check(!drainUnderLock,
	      "~SEObsSceneManager drains SESignalHandlerData's task queue "
	      "while holding m_mutex. That queue drains on its own thread, so "
	      "a task reaching any of this class's locking methods would "
	      "deadlock teardown -- variant A of the demonstration in "
	      "CORE-757. Disconnect, drain, and only then take the lock to "
	      "tear the members down (CORE-757)");
}

//
// --- SESignalHandlerData holds its owners weakly (CORE-757) -------------
//
// Two raw back-pointers used to live here, and the issue calls the first of
// them the one hidden edge that mattered: SEObsSceneManager *, dereferenced
// by five file-static signal callbacks to call Update(), and
// SEVideoCompositionBase *, whose owner the composition manager can replace
// or drop at any time. Both of their owners own this object, so neither can
// become a shared_ptr -- that is a ring refcounting cannot unwind -- which
// leaves weak_ptr as the only handle that is both safe to hold and honest
// about whether the target is still there.
//
// Raw is what nothing enforces. A weak handle makes "it has gone" a value
// the compiler forces every reader to deal with.
//
static void check_signal_handler_data_holds_its_owners_weakly()
{
	const std::string hdr = strip_line_comments(
		slurp("streamelements/SEObsSceneManager.hpp"));

	std::string flat;
	flat.reserve(hdr.size());

	for (std::size_t i = 0; i < hdr.size(); ++i) {
		if (!std::isspace(static_cast<unsigned char>(hdr[i])))
			flat += hdr[i];
	}

	check(flat.find("std::weak_ptr<SEObsSceneManager>m_obsSceneManager;") !=
		      std::string::npos,
	      "SESignalHandlerData no longer holds the scene manager as a "
	      "weak_ptr. It cannot be raw -- five signal callbacks "
	      "dereference it on OBS threads and only teardown ordering said "
	      "it was alive -- and it cannot be shared, because the scene "
	      "manager owns this object (CORE-757)");

	check(flat.find("std::weak_ptr<SEVideoCompositionBase>"
			"m_videoComposition;") != std::string::npos,
	      "SESignalHandlerData no longer holds the video composition as a "
	      "weak_ptr. The composition manager owns the composition and the "
	      "composition owns this, so strong is a ring and raw outlives "
	      "the composition whenever anything still holds this object "
	      "(CORE-757)");

	//
	// The shapes that came before, named so the failure explains itself
	// rather than leaving someone to rediscover why they were wrong.
	//
	check(flat.find("SEObsSceneManager*m_obsSceneManager") ==
		      std::string::npos,
	      "SESignalHandlerData is back to a raw pointer to the scene "
	      "manager that owns it (CORE-757)");

	check(flat.find("SEVideoCompositionBase*m_videoCompositionBase") ==
		      std::string::npos,
	      "SESignalHandlerData is back to a raw pointer to the video "
	      "composition that owns it (CORE-757)");

	//
	// And the accessor, because a weak member that every caller locks
	// inline is the boilerplate this refactor rejected.
	//
	check(flat.find("std::shared_ptr<SEObsSceneManager>ObsSceneManager()"
			"{returnm_obsSceneManager.lock();}") !=
		      std::string::npos,
	      "SESignalHandlerData::ObsSceneManager() is gone, so the "
	      "callbacks are locking the weak handle themselves (CORE-757)");
}

//
// --- The scene manager is attached where it is built (CORE-757) ---------
//
// AttachObsSignals() exists because a constructor cannot hand out a weak
// handle to itself: inside SEObsSceneManager(), make_shared has not
// returned, so weak_from_this() would be empty and every signal callback
// would find no manager at all. It therefore takes the handle from the
// container, and it is also where the OBS signals are connected -- so that
// the handle is in place before anything can fire rather than there being a
// window in which a signal arrives and finds it empty.
//
// Which makes the call a correctness requirement, not a convention: without
// it the manager has no signals connected at all and the whole scene-event
// surface is silent. Hence pinning the pair.
//
static void check_the_scene_manager_is_attached_where_it_is_built()
{
	const std::string gsm =
		strip_line_comments(slurp("streamelements/SEMain.cpp"));

	const auto built = gsm.find("m_obsSceneManager = std::make_shared<");
	const auto attached =
		gsm.find("m_obsSceneManager->AttachObsSignals(m_obsSceneManager)");

	check(built != std::string::npos,
	      "the scene manager is no longer built in Initialize() -- this "
	      "invariant needs updating (CORE-757)");

	check(attached != std::string::npos,
	      "nothing calls SEObsSceneManager::AttachObsSignals(), so the "
	      "manager is built with no OBS signals connected and no weak "
	      "handle in its callback data (CORE-757)");

	check(built < attached,
	      "AttachObsSignals() is called before the scene manager is "
	      "built (CORE-757)");

	//
	// The constructor must not build the callback data itself, which is
	// the shape that makes the weak handle empty.
	//
	const std::string ctor = function_body(
		strip_line_comments(
			slurp("streamelements/SEObsSceneManager.cpp")),
		"SEObsSceneManager::SEObsSceneManager(");

	check(!ctor.empty(),
	      "SEObsSceneManager constructor not found -- this invariant "
	      "needs updating (CORE-757)");

	check(ctor.find("new SESignalHandlerData") == std::string::npos,
	      "SEObsSceneManager builds its SESignalHandlerData in its own "
	      "constructor again. weak_from_this() is empty there, so the "
	      "data would hold a handle that never locks -- that is what "
	      "AttachObsSignals() is for (CORE-757)");

	//
	// Same for the composition path, which has the same problem and the
	// same answer.
	//
	const std::string composition = strip_line_comments(
		slurp("streamelements/SEVideoComposition.cpp"));

	check(composition.find("result->AttachObsSignals()") !=
		      std::string::npos,
	      "SECustomVideoComposition::Create() no longer attaches the "
	      "signal data, so the composition is built with no scene "
	      "signals armed (CORE-757)");

	check(composition.find("weak_from_this()") != std::string::npos,
	      "SECustomVideoComposition no longer passes weak_from_this() to "
	      "its signal data (CORE-757)");
}

//
// --- A deferred delete holds its services weakly (CORE-757) -------------
//
// Two objects in this plug-in are destroyed by Qt rather than by us, at a
// time nobody here chooses: SEBrowserWidget, whose owners hand the dock to
// SEDeleteDockWidgetWhenSafe() (CORE-777 and CORE-1922 are what make a
// synchronous delete unsafe), and ThemeChangeListener, which Shutdown()
// releases with deleteLater() and which therefore waits for an event-loop
// pass the plug-in no longer gets.
//
// Both routinely outlive Shutdown(). Holding a service strongly from there
// is not a ring and does not hang anything -- it quietly extends that
// service past the end of teardown, and everything the service owns with
// it. Measured, with the audit at the end of Shutdown(): one surviving
// background-worker widget held the composition manager, which held three
// custom compositions and their signal data, for a total of four services
// still standing; the theme listener held the message bus and, through it,
// the host event dispatcher and the websocket API server, for three more.
// Every one of them went away when these handles became weak.
//
// A failed lock in either place means the plug-in has shut down, which is
// exactly when there is no registry to unregister from, no composition to
// look up and no page to dispatch to.
//
static void check_deferred_deletes_hold_services_weakly()
{
	const std::string widget = strip_line_comments(
		slurp("streamelements/SEBrowserWidget.hpp"));

	struct Handle {
		const char *service;
		const char *member;
	};

	const Handle widgetHandles[] = {
		//
		// Two of the three name the interface the services container
		// publishes rather than the implementation behind it: the
		// websocketpp server, and the composition manager. The
		// weak-handle argument is unchanged by that -- what matters
		// is that a deferred widget delete cannot keep the service
		// alive, whichever type names it.
		//
		{"ISEApiMessageSink", "m_apiServer"},
		{"ISEVideoCompositionManager", "m_videoCompositionManager"},
		{"ISEHostEventDispatcher", "m_hostEventDispatcher"},
	};

	for (const Handle &h : widgetHandles) {
		const std::string weak = std::string("std::weak_ptr<") +
					 h.service + "> " + h.member + ";";
		const std::string strong = std::string("std::shared_ptr<") +
					   h.service + "> " + h.member + ";";

		const std::string why =
			std::string("SEBrowserWidget::") + h.member +
			" is not a weak_ptr. Its owners defer the delete, so a "
			"widget outlives Shutdown() and a strong handle keeps "
			"that service -- and whatever it owns -- alive with it "
			"(CORE-757)";

		check(widget.find(weak) != std::string::npos, why.c_str());
		check(widget.find(strong) == std::string::npos, why.c_str());
	}

	//
	// The listener is a nested class, and the root declares a message bus
	// of its own in the same header, so this has to read the class body
	// rather than the file.
	//
	const std::string listener = function_body(
		strip_line_comments(slurp("streamelements/SEMain.hpp")),
		"class ThemeChangeListener");

	check(!listener.empty(),
	      "cannot find ThemeChangeListener -- this invariant needs "
	      "updating (CORE-757)");

	const Handle listenerHandles[] = {
		{"SEHostEventDispatcher", "m_hostEventDispatcher"},
		{"SEMessageBus", "m_messageBus"},
	};

	for (const Handle &h : listenerHandles) {
		const std::string weak = std::string("std::weak_ptr<") +
					 h.service + "> " + h.member + ";";
		const std::string strong = std::string("std::shared_ptr<") +
					   h.service + "> " + h.member + ";";

		const std::string why =
			std::string("ThemeChangeListener::") + h.member +
			" is not a weak_ptr. Shutdown() releases this widget "
			"with deleteLater(), so it outlives teardown and a "
			"strong handle makes that service outlive it too "
			"(CORE-757)";

		check(listener.find(weak) != std::string::npos, why.c_str());
		check(listener.find(strong) == std::string::npos, why.c_str());
	}
}

//
// --- The handler file is on its way out of libobs and Qt (CORE-757) ------
//
// A ratchet, in the idiom of the one above: the number is a ceiling and a
// floor at once, so it moves only in the commit that moves it.
//
// It counts every token in SEApiMessageHandler.cpp that cannot be compiled
// without a libobs or Qt header -- 68 of them today, and the target is
// zero. At zero the translation unit that holds all 208 API_HANDLER_BEGIN
// blocks compiles in this suite, and every host API method becomes testable
// at once, in one file, with no obs-studio tree. Today it fails on its
// second include: SEConfig.hpp(3): cannot open include file 'obs-module.h'.
//
// The handlers stay in one file. Being able to read what the host exposes
// and what it does not is worth more than per-domain translation units, so
// the file stops talking to libobs and Qt instead: each family below moves
// to the service or SEUtils domain that owns that concern, and the handler
// body becomes a call.
//
// What this does not count, deliberately: calls to free helpers declared in
// SEUtils. A function whose declaration is clean compiles without libobs,
// and the test links its own definition -- test_session_signature already
// does exactly that for CreateCryptoSecureRandomNumberString(). Those are
// measured by what their headers drag in, which is a different number.
//
// Two hand counts of this came out at 53, then 87, before it was measured
// properly. Both searched obs_[a-z] and Q[A-Z], which miss every OBS_*
// constant -- 34 of the original 95, more than a third -- along with
// blog, the LOG_* levels, calldata_*, os_event_* and signal_handler_*.
// The families are spelled out one per row so the vocabulary is
// inherited rather than guessed at again.
//
// 95 to 1, and 1 is the floor: the dispatcher's QtPostTask in
// SEApiMessageHandlerBase::OnProcessMessageReceived. API calls run on
// the Qt thread by design, it is the macro CLAUDE.md mandates over a
// raw QMetaObject::invokeMethod, and it is already a link seam -- its
// impl is declared in a header whose closure is obs-free and Qt-free,
// so test_api_handler_infrastructure links its own definition. Every
// other family below is pinned at zero.
//
static void check_api_handler_obs_qt_tokens_only_go_down()
{
	//
	// Both halves of the split handler, summed. The infrastructure moved
	// into SEApiMessageHandlerBase.cpp and took 22 of these tokens with
	// it; counting one file would have read as progress that had not
	// happened. The ratchet is on the handler surface as a whole.
	//
	const std::string src =
		strip_line_comments(
			slurp("streamelements/SEApiMessageHandlerBase.cpp")) +
		"\n" +
		strip_line_comments(
			slurp("streamelements/SEApiMessageHandler.cpp"));

	struct Family {
		const char *what;
		const char *pattern;
		int expected;
	};

	//
	// Per family, so a failure says which concern moved rather than only
	// that the total did. Three families sit at zero and are floors now:
	// b*alloc, because nothing here allocates through libobs and nothing
	// should start; and blog with the LOG_* levels, because these files
	// log through SELog, whose declaration needs no libobs. A blog call
	// reappearing would put that include back.
	//
	const Family families[] = {
		{"libobs functions and types", R"(\bobs_[a-z]\w*)", 0},
		{"libobs constants", R"(\bOBS_[A-Z]\w*)", 0},
		{"blog", R"(\bblog\b)", 0},
		{"libobs log levels", R"(\bLOG_[A-Z]\w*)", 0},
		{"calldata", R"(\bcalldata_\w*)", 0},
		{"os_* from libobs/util", R"(\bos_[a-z]\w*)", 0},
		//
		// OS_* was missed by every family above: OBS_[A-Z] does not
		// match it, and os_[a-z] is case-sensitive. The one
		// occurrence was OS_EVENT_TYPE_AUTO, which has gone with the
		// os_event family -- so the gap is closed at zero rather than
		// discovered later at some other number.
		//
		{"libobs OS_ constants", R"(\bOS_[A-Z]\w*)", 0},
		{"libobs signal handlers", R"(\bsignal_handler_\w*)", 0},
		{"libobs allocation",
		 R"(\b(?:bfree|bzalloc|bmalloc|bstrdup)\b)", 0},
		{"Qt types", R"(\bQ[A-Z]\w*)", 0},
		{"Qt task macros", R"(\bQt(?:PostTask|ExecSync|DelayTask)\b)",
		 1},
	};

	int expected_total = 0;

	for (const Family &f : families) {
		expected_total += f.expected;

		const int n = static_cast<int>(
			count_matches(src, std::regex(f.pattern)));

		if (n == f.expected)
			continue;

		std::ostringstream msg;

		msg << "the API handler sources: " << f.what << " -- " << n
		    << " occurrence(s), expected " << f.expected << ". ";

		if (n > f.expected)
			msg << "Nothing new may reach libobs or Qt from "
			       "these files: put the implementation on the "
			       "service "
			       "or SEUtils domain that owns the concern, and "
			       "call that from the handler (CORE-757).";
		else
			msg << "If you removed some, lower the number here in "
			       "the same commit -- this count is a floor as "
			       "well as a ceiling, so progress is recorded "
			       "rather than assumed (CORE-757).";

		check(false, msg.str().c_str());
	}

	//
	// Keeps the headline in the comment above honest: the rows and the
	// total are edited together or not at all.
	//
	check(expected_total == 1,
	      "the per-family counts no longer sum to 1 -- update the total "
	      "in the comment above in the same commit (CORE-757)");
}

//
// --- The API call lock is per translation unit, on purpose (CORE-757) ----
//
// API_HANDLER_BEGIN has one definition, in SEApiMessageHandler.hpp. The lock
// it takes does not: the macro names `s_sync_api_call_mutex` unqualified, and
// each expanding translation unit defines its own. That reads like an
// oversight and is the opposite.
//
// showModalDialog's body calls SEBrowserDialogManager::DeserializeModalDialog,
// which calls dialog->exec() synchronously. So it holds the lock of the TU it
// was compiled in for the entire lifetime of the modal dialog -- and the only
// way that dialog ever closes is its own endModalDialog / endDialog handler,
// compiled in SEDialogApiMessageHandler.cpp. Share one mutex between them and
// the exit
// path blocks on the lock its own opener is holding, for good. The mutex is
// recursive, which does not help: the two run on different threads.
//
// Before the macro moved into the header there were two copies of it, one per
// TU, and the two lock domains were a side effect of that duplication rather
// than anything anybody had written down. This is what writes it down.
//
static void check_the_api_call_lock_stays_per_translation_unit()
{
	const std::string header =
		slurp("streamelements/SEApiMessageHandlerBase.hpp");

	//
	// One definition of the shape.
	//
	std::size_t defs = 0;

	for (std::size_t i = header.find("#define API_HANDLER_BEGIN");
	     i != std::string::npos;
	     i = header.find("#define API_HANDLER_BEGIN", i + 1))
		++defs;

	check(defs == 1,
	      "SEApiMessageHandlerBase.hpp must define API_HANDLER_BEGIN "
	      "exactly once -- it is the single definition every "
	      "registering "
	      "translation unit expands (CORE-757)");

	//
	// And the lock it takes has to be the unqualified name, so that it
	// binds to the definition in whichever TU expands it.
	//
	const std::size_t begin_at = header.find("#define API_HANDLER_BEGIN");
	const std::size_t end_at =
		header.find("#define API_HANDLER_END", begin_at);

	check(end_at != std::string::npos,
	      "API_HANDLER_END not found after API_HANDLER_BEGIN -- this "
	      "invariant cannot locate the macro body (CORE-757)");

	const std::string macro = header.substr(begin_at, end_at - begin_at);

	check(macro.find("s_sync_api_call_mutex") != std::string::npos,
	      "API_HANDLER_BEGIN no longer locks s_sync_api_call_mutex. If the "
	      "lock moved onto the handler object or into the dispatcher, "
	      "every API call shares one domain and a modal dialog can no "
	      "longer be closed -- see the comment on this check (CORE-757)");

	check(macro.find("::s_sync_api_call_mutex") == std::string::npos,
	      "API_HANDLER_BEGIN qualifies s_sync_api_call_mutex, which binds "
	      "every expansion to one mutex. It must stay unqualified so each "
	      "translation unit supplies its own (CORE-757)");

	//
	// Two expanding TUs, two definitions, neither carrying its own copy
	// of the macro any more.
	//
	struct Expander {
		const char *path;
		const char *what;
	};

	const Expander expanders[] = {
		{"streamelements/SEApiMessageHandler.cpp",
		 "the host API handlers"},
		{"streamelements/SEDialogApiMessageHandler.cpp",
		 "the dialog handlers that close a modal dialog"},
	};

	for (const Expander &e : expanders) {
		const std::string src = slurp(e.path);

		check(src.find("API_HANDLER_BEGIN(") != std::string::npos,
		      "this invariant expects this file to register handlers, "
		      "and it no longer does -- it needs updating (CORE-757)");

		check(src.find("#define API_HANDLER_") == std::string::npos,
		      "a second copy of the API handler macros has appeared. "
		      "There is one definition, in "
		      "SEApiMessageHandlerBase.hpp (CORE-757)");

		check(strip_line_comments(src).find(
			      "static std::recursive_mutex "
			      "s_sync_api_call_mutex;") != std::string::npos,
		      "this file expands API_HANDLER_BEGIN but does not define "
		      "its own s_sync_api_call_mutex. It must: sharing one "
		      "with the other expander deadlocks every modal dialog "
		      "(CORE-757)");
	}

	//
	// The reason above rests on the modal dialog still being opened with a
	// blocking exec() from inside a handler body. If that ever stops being
	// true, the two domains may be able to merge -- but it should be a
	// decision, not a surprise.
	//
	const std::string modal = function_body(
		strip_line_comments(
			slurp("streamelements/SEBrowserDialogManager.cpp")),
		"SEBrowserDialogManager::DeserializeModalDialog");

	check(!modal.empty(),
	      "DeserializeModalDialog not found -- the premise of this "
	      "invariant can no longer be checked (CORE-757)");

	check(modal.find("exec()") != std::string::npos,
	      "DeserializeModalDialog no longer blocks in exec(). That is the "
	      "whole reason the API call lock is per translation unit, so "
	      "revisit this check and the comment on API_HANDLER_BEGIN rather "
	      "than deleting either (CORE-757)");
}

//
// The trace-log-level memo is read from every thread that logs, so it has to
// be a once-guaranteed static rather than a hand-rolled flag.
//
// The shape this bans: `static bool has_result` plus a `static bool result`,
// read and written with no synchronisation. It computed the right answer --
// the flag was assigned, below the loop, so argv was walked once -- but it was
// a data race, and the flag's appearance in the loop condition, where it could
// never be true, is what made it read as a broken memo. The replacement is a
// function-local `static const bool` initialised from a lambda, which the
// compiler guards.
//
// Pinned by a source invariant because there is no other way to reach it: the
// body needs QCoreApplication::arguments(), so SEAppEnvUtils.cpp cannot be
// compiled in this suite, and the race is not observable from a test even
// where it can.
//
static void check_the_trace_log_level_memo_is_computed_once()
{
	const std::string src = strip_line_comments(
		slurp("streamelements/SEUtils/SEAppEnvUtils.cpp"));

	const std::string body = function_body(src, "bool IsTraceLogLevel()");

	check(!body.empty(),
	      "IsTraceLogLevel() not found in SEAppEnvUtils.cpp -- has it "
	      "moved? (CORE-757)");

	if (body.empty())
		return;

	//
	// Positive: the answer is a const static initialised in place, which is
	// the form the standard initialises exactly once.
	//
	check(body.find("static const bool") != std::string::npos,
	      "IsTraceLogLevel() must memoize into a function-local "
	      "`static const bool` initialised from a lambda -- that form is "
	      "initialised exactly once even when several threads arrive "
	      "together, which a plain flag is not (CORE-757)");

	//
	// Negative: no mutable static left to race on. `static const` is
	// excluded so the positive check above does not trip this one.
	//
	std::string mutable_statics = body;

	for (const std::string &token :
	     {std::string("static const"), std::string("static constexpr")}) {
		for (;;) {
			const auto at = mutable_statics.find(token);

			if (at == std::string::npos)
				break;

			mutable_statics.erase(at, token.size());
		}
	}

	check(mutable_statics.find("static") == std::string::npos,
	      "IsTraceLogLevel() has a mutable static again. A flag written "
	      "after it is read is a data race on every thread that logs; "
	      "memoize with `static const bool x = []{...}();` instead "
	      "(CORE-757)");
}

//
// Part 2's ratchet: the obs and Qt headers in a translation unit's include
// closure, which is what decides whether it can be compiled in this suite.
//
// The infrastructure half is at zero and is pinned there absolutely. It got
// there by naming the five SEUtils domains it uses instead of the SEUtils.hpp
// umbrella, and the umbrella is the way back: re-adding that one line puts
// five obs headers and eleven Qt ones into the closure for two tokens of use,
// and nothing about the build would complain. The token ratchet would not
// notice either -- it counts what the source says, not what it includes --
// so this is the check that holds that commit in place.
//
// The handler half is a moving number and a ceiling, lowered by the commit
// that lowers it. Unlike the token ratchet it falls only when the LAST path
// to a header is cut -- obs.h alone has fifteen independent introducers --
// so it sits flat and then collapses. That is understood and accepted: it is
// the final assertion that the handlers can join the suite, not a progress
// meter. Use the token ratchet to watch progress.
//
static bool try_slurp(const std::string &relpath, std::string &out)
{
	std::ifstream in(std::string(se_tests::kRepoRoot) + "/" + relpath);

	if (!in)
		return false;

	std::stringstream ss;
	ss << in.rdbuf();
	out = ss.str();
	return true;
}

static void include_closure(const std::string &root,
			    std::vector<std::string> &obs,
			    std::vector<std::string> &qt)
{
	//
	// The include directories the plug-in builds with, in the order the
	// compiler searches them. A header that resolves inside the repo is
	// followed; one that does not is external, and external is what is
	// being counted.
	//
	static const char *const kSearchPath[] = {
		"streamelements", "streamelements/SEUtils", "",
		"deps/cef-stub",  "streamelements/deps",
	};

	const std::regex inc(R"(#[ \t]*include[ \t]*[<"]([^">]+)[">])");
	const std::regex is_obs(
		R"(obs[\w.-]*\.hp?p?|(?:util|graphics|media-io|callback)/.*)");
	const std::regex is_qt(R"(Q[A-Z]\w*|Qt\w*(?:/.*)?)");

	std::vector<std::string> queue{root};
	std::vector<std::string> seen;
	std::vector<std::string> external;

	while (!queue.empty()) {
		const std::string file = queue.back();
		queue.pop_back();

		if (std::find(seen.begin(), seen.end(), file) != seen.end())
			continue;

		seen.push_back(file);

		std::string raw;

		if (!try_slurp(file, raw))
			continue;

		const std::string body = strip_line_comments(raw);
		const auto slash = file.find_last_of('/');
		const std::string dir = slash == std::string::npos
						? std::string()
						: file.substr(0, slash);

		for (auto it = std::sregex_iterator(body.begin(), body.end(),
						    inc);
		     it != std::sregex_iterator(); ++it) {
			const std::string header = (*it)[1].str();

			std::vector<std::string> candidates;

			if (!dir.empty())
				candidates.push_back(dir + "/" + header);

			for (const char *const d : kSearchPath) {
				candidates.push_back(*d ? std::string(d) + "/" +
								     header
							: header);
			}

			std::string resolved;

			for (const std::string &c : candidates) {
				if (std::filesystem::exists(
					    std::string(se_tests::kRepoRoot) +
					    "/" + c)) {
					resolved = c;
					break;
				}
			}

			if (resolved.empty())
				external.push_back(header);
			else
				queue.push_back(resolved);
		}
	}

	std::sort(external.begin(), external.end());
	external.erase(std::unique(external.begin(), external.end()),
		       external.end());

	for (const std::string &h : external) {
		if (std::regex_match(h, is_obs))
			obs.push_back(h);
		else if (std::regex_match(h, is_qt))
			qt.push_back(h);
	}
}

static void report_closure(const char *root, const char *what,
			   std::size_t expected_obs, std::size_t expected_qt)
{
	std::vector<std::string> obs, qt;

	include_closure(root, obs, qt);

	char msg[1024];

	if (obs.size() != expected_obs || qt.size() != expected_qt) {
		std::string found;

		for (const std::string &h : obs)
			found += " " + h;

		for (const std::string &h : qt)
			found += " " + h;

		std::snprintf(
			msg, sizeof(msg),
			"%s: %zu obs and %zu Qt header(s) in the include "
			"closure, expected %zu and %zu. Found:%s. This count "
			"is a floor as well as a ceiling -- if you removed "
			"some, lower it here in the same commit (CORE-757)",
			what, obs.size(), qt.size(), expected_obs, expected_qt,
			found.c_str());

		check(false, msg);
	}
}

static void check_handler_include_closure_only_goes_down()
{
	//
	// Zero, absolutely. The five domain headers this file names in place
	// of SEUtils.hpp are what hold it there.
	//
	report_closure("streamelements/SEApiMessageHandlerBase.cpp",
		       "the API handler infrastructure", 0, 0);

	//
	// The 208 handler bodies, which dereference the services they are
	// handed and so drag in whatever those services' headers need.
	// Zero is the end state. The ladder ran 44 when part 2 was
	// written, then 8/31; 7/25 once SEMenuManager.hpp and
	// SENativeObsUIControlsManager.hpp left the closure, they being the
	// only path to obs-hotkey.h and to six Qt headers; and 7/22 once
	// SEObsSceneManager.hpp left it, taking QAbstractItemModel, QObject
	// and QToolButton with it. So it does not only sit flat and then
	// collapse -- it moves whenever an interface cuts the last path to
	// something, which is why it is a floor as well as a ceiling.
	//
	// Thirteen service interfaces took it to 7/22 and no further,
	// because the last dirty include was never a service: it was
	// SEBrowserWidget.hpp, reached because three bodies call
	// SEApiMessageHandlerBase::GetBrowserWidget() and then methods on
	// the result -- the handler's own widget. It had been arriving
	// through SEBrowserWidgetManager.hpp, which is why that header's
	// closure measured as the identical set: a shared source, not a
	// cause. ISEVideoCompositionViewHost is what ended it.
	//
	// From here this stops being a ratchet and becomes the invariant
	// that keeps the file abstract: a body reaching libobs or Qt again,
	// directly or through a header, fails the suite and the message
	// names what came back through.
	//
	// Two things zero does NOT mean, both learned here the hard way.
	// It is not compilability -- delete the include that satisfied a
	// complete type and this reads zero while the file stops compiling,
	// which is exactly what happened one commit ago. And it is not
	// linkability: not one of the twenty services the container still
	// carries concretely can be compiled in tests/, every one of their
	// .cpp files needing obs or Qt, so a test TU has no definition to
	// call even now. Both blockers are real and neither is counted
	// here.
	//
	report_closure("streamelements/SEApiMessageHandler.cpp",
		       "the API handler bodies", 0, 0);
}

//
// Every typed getter in the local CefValue model is
// `if (m_type != VTYPE_X) throw;` (deps/cef-stub/cef_value.cpp), and a bare
// throw outside a catch block calls std::terminate. On top of that,
// CefListValue::GetValue is an unchecked std::vector subscript
// (deps/cef-stub/cef_value_list.cpp), so reading index 0 of an empty list is
// undefined behaviour rather than an error.
//
// Both mean the same thing for a host API method: a body that reads a
// page-supplied argument without first checking the list size and the
// value's type is a process kill that page JavaScript can trigger by
// sending the wrong shape. Five were reachable that way, found by
// test_api_handler_bodies and fixed in the same commit as this check:
// showCentralWidget (a dictionary, and then a string behind HasKey alone),
// removeDockingWidgetsByIds and removeBackgroundWorkersByIds (a list, and
// then each of its elements), and the getAvailable{Audio,Video}
// EncoderClassProperties pair (index 0 of a list that may be empty).
//
// A sixth survived that first pass, and the reason is instructive: the
// original three rules all matched on `args->GetX(i)`, and setStartupFlags
// read its argument one indirection further out, as
// `args->GetValue(0)->GetInt()`. Same bare throw, same process kill --
// setStartupFlags("x") was enough -- and invisible to a scan looking for
// the shorter spelling. Rule "value" below is that hole closed. The lesson
// is about the shape of this check rather than about that handler: a read
// has more than one spelling, so each spelling needs its own rule.
//
// This is the gate for all 208 bodies rather than only those five. The
// behavioural tests cover the five; this covers the two hundred that have
// no behavioural test, and the ones nobody has written yet. It reads the
// source, so a body compiled out behind SE_ENABLE_WYVRN or
// SE_ENABLE_CENTRAL_WIDGET_DECORATIONS is still checked.
//
// Four rules, each named separately so a failure says which one broke:
//
//   size   an indexed read of args needs an args->GetSize() test
//   type   a TYPED indexed read needs the type of that index checked
//   key    a typed read of a dictionary key needs that key's type checked,
//          because HasKey answers for presence and not for type
//   value  a typed read through the value handle --
//          args->GetValue(i)->GetX() -- needs the same check as the
//          indexed spelling rule "type" covers
//
static void check_handler_bodies_type_check_before_they_read()
{
	//
	// Whitespace is removed rather than collapsed, as the other handler
	// invariants do it: a read and its guard both wrap freely across
	// lines here, and a wrapped one must not slip through.
	//
	const std::string src = strip_line_comments(
		slurp("streamelements/SEApiMessageHandler.cpp"));

	std::string flat;
	flat.reserve(src.size());

	for (std::size_t i = 0; i < src.size(); ++i) {
		if (!std::isspace(static_cast<unsigned char>(src[i])))
			flat += src[i];
	}

	struct Typed {
		const char *getter;
		const char *vtype;
	};

	const Typed typed[] = {{"GetString", "VTYPE_STRING"},
			       {"GetInt", "VTYPE_INT"},
			       {"GetBool", "VTYPE_BOOL"},
			       {"GetDouble", "VTYPE_DOUBLE"},
			       {"GetList", "VTYPE_LIST"},
			       {"GetDictionary", "VTYPE_DICTIONARY"},
			       {"GetBinary", "VTYPE_BINARY"}};

	const std::string open = "API_HANDLER_BEGIN(\"";

	std::size_t bodies = 0;
	std::size_t violations = 0;

	for (std::size_t at = flat.find(open); at != std::string::npos;
	     at = flat.find(open, at + 1)) {
		const std::size_t nameBegin = at + open.size();
		const std::size_t nameEnd = flat.find('"', nameBegin);

		if (nameEnd == std::string::npos)
			continue;

		const std::string name =
			flat.substr(nameBegin, nameEnd - nameBegin);

		const std::size_t end = flat.find("API_HANDLER_END", nameEnd);

		if (end == std::string::npos)
			continue;

		const std::string body = flat.substr(nameEnd, end - nameEnd);

		++bodies;

		const bool hasSizeTest = body.find("args->GetSize()") !=
					 std::string::npos;

		//
		// Rule "size". Any read of args by index at all, typed or
		// not: args->GetValue(0) on an empty list is the undefined
		// subscript, and it needs no type to be wrong.
		//
		std::smatch m;

		if (std::regex_search(body, m,
				      std::regex(R"(args->Get\w+\(\d+\))")) &&
		    !hasSizeTest) {
			std::fprintf(stderr,
				     "FAIL: %s reads an argument by index "
				     "without testing args->GetSize() -- "
				     "CefListValue::GetValue is an unchecked "
				     "vector subscript\n",
				     name.c_str());
			++violations;
		}

		// Rule "type".
		for (const Typed &t : typed) {
			const std::regex read(std::string("args->") + t.getter +
					      R"(\((\d+)\))");

			for (std::sregex_iterator
				     it(body.begin(), body.end(), read),
			     last;
			     it != last; ++it) {
				const std::string index = (*it)[1].str();

				const std::string byType = "args->GetType(" +
							   index +
							   ")==" + t.vtype;
				const std::string byValue =
					"args->GetValue(" + index +
					")->GetType()==" + t.vtype;

				if (body.find(byType) != std::string::npos ||
				    body.find(byValue) != std::string::npos)
					continue;

				std::fprintf(
					stderr,
					"FAIL: %s calls args->%s(%s) without "
					"checking that index is %s -- the "
					"model does a bare throw on a "
					"mismatch, which is std::terminate\n",
					name.c_str(), t.getter, index.c_str(),
					t.vtype);
				++violations;
			}
		}

		//
		// Rule "value". The same read, spelled through the value
		// handle rather than the list: args->GetValue(0)->GetInt().
		// Either guard satisfies it, since both ask the same
		// question of the same value.
		//
		for (const Typed &t : typed) {
			const std::regex read(
				std::string(R"(args->GetValue\((\d+)\)->)") +
				t.getter + R"(\(\))");

			for (std::sregex_iterator
				     it(body.begin(), body.end(), read),
			     last;
			     it != last; ++it) {
				const std::string index = (*it)[1].str();

				const std::string byType = "args->GetType(" +
							   index +
							   ")==" + t.vtype;
				const std::string byValue =
					"args->GetValue(" + index +
					")->GetType()==" + t.vtype;

				if (body.find(byType) != std::string::npos ||
				    body.find(byValue) != std::string::npos)
					continue;

				std::fprintf(
					stderr,
					"FAIL: %s calls "
					"args->GetValue(%s)->%s() without "
					"checking that value is %s -- the "
					"model does a bare throw on a "
					"mismatch, which is std::terminate\n",
					name.c_str(), index.c_str(), t.getter,
					t.vtype);
				++violations;
			}
		}

		// Rule "key".
		for (const Typed &t : typed) {
			//
			// A custom delimiter, because the pattern itself
			// contains `)"` -- which ends a plain R"(...)" early
			// and turns the rest of the line into a syntax error.
			//
			const std::regex read(std::string(R"((\w+)->)") +
					      t.getter +
					      R"RX(\("([^"]+)"\))RX");

			for (std::sregex_iterator
				     it(body.begin(), body.end(), read),
			     last;
			     it != last; ++it) {
				const std::string var = (*it)[1].str();
				const std::string key = (*it)[2].str();

				// Handled by rule "type" above.
				if (var == "args")
					continue;

				const std::string guard = var + "->GetType(\"" +
							  key +
							  "\")==" + t.vtype;

				if (body.find(guard) != std::string::npos)
					continue;

				std::fprintf(
					stderr,
					"FAIL: %s reads %s->%s(\"%s\") "
					"without checking that key's type -- "
					"HasKey answers for presence, not "
					"type, and a mismatch is "
					"std::terminate\n",
					name.c_str(), var.c_str(), t.getter,
					key.c_str());
				++violations;
			}
		}
	}

	//
	// Non-vacuity. If the body scan ever stops finding bodies -- a macro
	// rename, a reformat the flattening does not survive -- this check
	// would pass by reading nothing at all, which is how a regression
	// gate quietly stops being one.
	//
	check(bodies >= 200,
	      "the handler body scan must find the API_HANDLER_BEGIN blocks; "
	      "fewer than 200 means the scan broke, not that the file shrank");

	check(violations == 0,
	      "every host API body must check size and type before reading a "
	      "page-supplied argument");
}

//
// --- Every stand-in can answer the handler that calls it.
//
// tests/ replaces thirty services: thirteen interfaces are faked and
// fifteen concrete classes have their definitions supplied, plus the WYVRN
// manager. A stand-in that only RECORDS a parameter the handler passes
// `result` to looks perfectly reasonable and quietly makes the handler
// untestable -- the reply is then whatever the dispatcher pre-set, every
// time, so a test can assert the call but never the answer.
//
// Four were like that, found by hand while writing the contract table and
// fixed in the same commit as this check. Three of them --
// SerializeProviders and its two siblings -- take the result BY VALUE,
// which is the second shape: assigning the handle writes into a local and
// the caller sees nothing, so those have to mutate what it points at.
//
// Both are decidable from two facts, which is why this is a source
// invariant rather than a comment: does the handler hand `result` to this
// method, and what does the stand-in do with the matching parameter.
//
// It reads tests/ rather than streamelements/, unlike every other check
// here. That is the point -- the production code is fine either way, and
// what rots is the stand-in beside a newly added interface method.
//
//
// The other side of the argument the gate above checks.
//
// check_handler_bodies_type_check_before_they_read reads handler BODIES,
// and that is only half the surface. A body that reads nothing itself but
// hands args->GetValue(0) to a service is not safe: the service reads the
// value, through the same getters, and `if (m_type != VTYPE_X) throw;`
// outside a catch is std::terminate wherever it is written. Seven service
// methods were in exactly that state while the body gate reported all 208
// bodies clean -- showNonModalDialog, showModalDialog, openPopupWindow,
// showStatusBarTemporaryMessage, setEncodingSettings, setStreamingSettings
// and streamingBandwidthTestBegin, 46 unguarded reads between them, every
// one reachable from any page with one wrong argument.
//
// So: for every method a handler hands a raw page value to, the parameter
// that receives it must have its type checked before it is read, and the
// dictionary members read off it must have theirs checked too -- HasKey
// answers for presence, and GetString(k) is `m_map[k]->GetString()`, the
// same throwing getter.
//
// Deliberately conservative in one way: a parameter passed to a VALIDATOR
// before it is read counts as checked, because that is how the ten
// add*SceneItem* handlers are safe -- IsSceneItemInfoValid() tests the
// type one call deeper. Reporting those would make this gate cry wolf, and
// a gate that cries wolf gets deleted.
//
// A validator is matched by shape -- `Is*`, `Validate*` or `Check*` -- and
// not by "any preceding call", which is what this note used to claim. The
// broader rule was tried first and rejected because it was silently too
// weak: GetVideoComposition(input) runs before the read in
// SetObsScenePropertiesById, so escaping on any call hid a real defect.
// Narrowing it to those three prefixes is what let that one be found.
//
// The honest limit of the narrow rule is the obvious one: a method named
// Is*/Validate*/Check* that does not in fact test the type silences a real
// finding. The escape trades a false positive for a false negative, and
// that is the right trade only because the name has to be chosen to earn
// it.
//
static void check_services_type_check_what_the_handlers_hand_them()
{
	const std::string source = strip_line_comments(
		slurp("streamelements/SEApiMessageHandler.cpp"));

	std::string handler;
	handler.reserve(source.size());

	for (std::size_t i = 0; i < source.size(); ++i) {
		if (!std::isspace(static_cast<unsigned char>(source[i])))
			handler += source[i];
	}

	//
	// Every (method, parameter position) a raw page value travels to.
	// Walked by hand rather than matched, because the arguments nest and
	// a regex cannot count parentheses.
	//
	std::set<std::pair<std::string, std::size_t>> handed;

	const std::regex call(R"((\w+)\()");

	for (std::sregex_iterator it(handler.begin(), handler.end(), call),
	     last;
	     it != last; ++it) {
		const std::string name = (*it)[1].str();

		if (name == "GetValue" || name == "GetType" ||
		    name == "GetSize")
			continue;

		std::size_t at = static_cast<std::size_t>((*it).position()) +
				 (*it).length();
		int depth = 1;
		std::string args;

		while (at < handler.size() && depth) {
			const char c = handler[at];

			if (c == '(') {
				++depth;
			} else if (c == ')') {
				--depth;

				if (!depth)
					break;
			}

			args += c;
			++at;
		}

		if (args.find("args->GetValue(") == std::string::npos)
			continue;

		// Split at depth 0 to learn each argument's position.
		std::vector<std::string> parts;
		std::string cur;
		int d = 0;

		//
		// Only brackets, deliberately: `<` and `>` cannot be
		// counted as nesting here because every `->` in the
		// flattened text would close a level that nothing opened,
		// and then no argument is ever seen at depth 0.
		//
		for (const char c : args) {
			if (c == '(' || c == '[')
				++d;
			else if (c == ')' || c == ']')
				--d;

			if (c == ',' && d == 0) {
				parts.push_back(cur);
				cur.clear();
			} else {
				cur += c;
			}
		}

		parts.push_back(cur);

		for (std::size_t pos = 0; pos < parts.size(); ++pos) {
			if (std::regex_match(
				    parts[pos],
				    std::regex(R"(args->GetValue\(\d+\))")))
				handed.insert(std::make_pair(name, pos));
		}
	}

	check(handed.size() >= 60,
	      "the handler must still be handing raw page values to scores of "
	      "service methods; a much smaller number means this scan broke");

	//
	// Now the services. Every .cpp and .hpp under streamelements/,
	// flattened the same way, so a definition that wraps is still found.
	//
	const std::string dir =
		std::string(se_tests::kRepoRoot) + "/streamelements";

	std::error_code ec;
	std::filesystem::directory_iterator walk(dir, ec);

	check(!ec, "cannot read streamelements/ -- this invariant would then "
		   "pass vacuously");

	std::vector<std::filesystem::path> files;

	for (std::filesystem::directory_iterator end; walk != end && !ec;
	     walk.increment(ec)) {
		files.push_back(walk->path());
	}

	struct Typed {
		const char *getter;
		const char *vtype;
	};

	const Typed typed[] = {{"GetString", "VTYPE_STRING"},
			       {"GetInt", "VTYPE_INT"},
			       {"GetBool", "VTYPE_BOOL"},
			       {"GetDouble", "VTYPE_DOUBLE"},
			       {"GetList", "VTYPE_LIST"},
			       {"GetDictionary", "VTYPE_DICTIONARY"},
			       {"GetBinary", "VTYPE_BINARY"}};

	std::size_t examined = 0;
	std::size_t violations = 0;

	for (const std::filesystem::path &path : files) {
		const std::string ext = path.extension().string();

		if (ext != ".hpp" && ext != ".cpp")
			continue;

		std::ifstream in(path.string());

		if (!in)
			continue;

		std::ostringstream buf;
		buf << in.rdbuf();

		const std::string text = strip_line_comments(buf.str());

		std::string flat;
		flat.reserve(text.size());

		for (std::size_t i = 0; i < text.size(); ++i) {
			if (!std::isspace(static_cast<unsigned char>(text[i])))
				flat += text[i];
		}

		const std::string file = path.filename().string();

		//
		// Not `pair<const std::string, ...>`: that is a map's
		// element type, and binding it to a set's element
		// constructs a temporary pair on every iteration.
		// -Wrange-loop-construct says so on clang, and MSVC does
		// not -- the fourth clang-only diagnostic in this series.
		//
		for (const std::pair<std::string, std::size_t> &want : handed) {
			const std::string &method = want.first;
			const std::size_t pos = want.second;

			//
			// A definition rather than a call: the name is
			// preceded by `::` (out of line) or by a type (an
			// inline body in a header), and is followed by a
			// parameter list and then a brace.
			//
			const std::string needle = method + "(";

			for (std::size_t at = flat.find(needle);
			     at != std::string::npos;
			     at = flat.find(needle, at + 1)) {
				std::size_t p = at + needle.size();
				int depth = 1;
				std::string params;

				while (p < flat.size() && depth) {
					const char c = flat[p];

					if (c == '(') {
						++depth;
					} else if (c == ')') {
						--depth;

						if (!depth)
							break;
					}

					params += c;
					++p;
				}

				if (p >= flat.size() || flat[p] != ')')
					continue;

				// A definition, not a declaration or a call.
				std::size_t brace = p + 1;

				while (brace < flat.size() &&
				       flat[brace] != '{' &&
				       flat[brace] != ';' && flat[brace] != ')')
					++brace;

				if (brace >= flat.size() || flat[brace] != '{')
					continue;

				if (params.find("CefRefPtr<CefValue>") ==
				    std::string::npos)
					continue;

				// The body.
				int braces = 0;
				std::size_t end = brace;

				while (end < flat.size()) {
					if (flat[end] == '{') {
						++braces;
					} else if (flat[end] == '}') {
						--braces;

						if (!braces)
							break;
					}

					++end;
				}

				const std::string body =
					flat.substr(brace, end - brace + 1);

				// The parameter at `pos`, by name.
				std::vector<std::string> names;
				std::string cur;
				int d = 0;

				for (const char c : params) {
					if (c == '(' || c == '<')
						++d;
					else if (c == ')' || c == '>')
						--d;

					if (c == ',' && d == 0) {
						names.push_back(cur);
						cur.clear();
					} else {
						cur += c;
					}
				}

				names.push_back(cur);

				if (pos >= names.size())
					continue;

				std::smatch id;
				const std::string decl = names[pos];

				if (!std::regex_search(
					    decl, id,
					    std::regex(R"((\w+)\s*$)")))
					continue;

				const std::string var = id[1].str();

				if (var.empty() ||
				    decl.find("CefRefPtr<CefValue>") ==
					    std::string::npos)
					continue;

				++examined;

				//
				// Rule "parameter": the value itself.
				//
				for (const Typed &t : typed) {
					const std::string read =
						var + "->" + t.getter + "()";

					const std::size_t readAt =
						body.find(read);

					if (readAt == std::string::npos)
						continue;

					const std::string before =
						body.substr(0, readAt);

					if (before.find(var + "->GetType()") !=
					    std::string::npos)
						continue;

					//
					// Handed to a validator first, which
					// is how the ten add*SceneItem*
					// handlers are safe: their type
					// check lives in
					// IsSceneItemInfoValid, one call
					// deeper. Matched by shape rather
					// than by any call at all, so that
					// GetVideoComposition(input) does
					// not silence a real finding -- it
					// did, while this was written.
					//
					if (std::regex_search(
						    before,
						    std::regex(
							    R"((?:Is|Validate|Check)\w*\()" +
							    var + R"([,)])")))
						continue;

					std::fprintf(
						stderr,
						"FAIL: %s::%s reads %s->%s() "
						"without checking its type, "
						"and a handler hands that "
						"parameter a raw page value "
						"-- the model does a bare "
						"throw on a mismatch, which "
						"is std::terminate\n",
						file.c_str(), method.c_str(),
						var.c_str(), t.getter);
					++violations;
				}

				//
				// Rule "element": a value taken out of a
				// list by index, which is a third spelling
				// again -- `servers->GetValue(i)->
				// GetDictionary()`. The index is whatever
				// expression the loop uses, so it is matched
				// rather than assumed, and the guard has to
				// ask about the same one.
				//
				// Added because a mutation escaped: deleting
				// the element type check in
				// BeginBandwidthTest left this gate green.
				//
				for (const Typed &t : typed) {
					const std::regex element(
						std::string(
							R"((\w+)->GetValue\(([^()]+)\)->)") +
						t.getter + R"(\(\))");

					for (std::sregex_iterator
						     it(body.begin(),
							body.end(), element),
					     last;
					     it != last; ++it) {
						const std::string owner =
							(*it)[1].str();
						const std::string index =
							(*it)[2].str();

						const std::string guard =
							owner + "->GetValue(" +
							index + ")->GetType()";

						if (body.find(guard) !=
						    std::string::npos)
							continue;

						std::fprintf(
							stderr,
							"FAIL: %s::%s reads "
							"%s->GetValue(%s)->%s()"
							" without checking "
							"that element's type "
							"-- the mismatch is "
							"std::terminate\n",
							file.c_str(),
							method.c_str(),
							owner.c_str(),
							index.c_str(),
							t.getter);
						++violations;
					}
				}

				//
				// Rule "member": the keys read off it. Same
				// rule as the body gate's, and the same
				// reason -- GetString(k) forwards to the
				// value's own throwing getter.
				//
				for (const Typed &t : typed) {
					const std::regex member(
						std::string(R"((\w+)->)") +
						t.getter +
						R"RX(\("([^"]+)"\))RX");

					for (std::sregex_iterator
						     it(body.begin(),
							body.end(), member),
					     last;
					     it != last; ++it) {
						const std::string owner =
							(*it)[1].str();
						const std::string key =
							(*it)[2].str();

						//
						// Both polarities, because a
						// gate reads `==VTYPE_X &&`
						// and a refusal reads
						// `!=VTYPE_X ||`, and both
						// spellings, because the
						// type of a key can be asked
						// of the dictionary or of the
						// value it holds. All four
						// ask the same question.
						//
						const std::string byKey =
							owner + "->GetType(\"" +
							key + "\")";
						const std::string byValue =
							owner +
							"->GetValue(\"" + key +
							"\")->GetType()";

						if (body.find(byKey +
							      "==" + t.vtype) !=
							    std::string::npos ||
						    body.find(byKey +
							      "!=" + t.vtype) !=
							    std::string::npos ||
						    body.find(byValue +
							      "==" + t.vtype) !=
							    std::string::npos ||
						    body.find(byValue +
							      "!=" + t.vtype) !=
							    std::string::npos)
							continue;

						//
						// Or a validator vouched for
						// the whole value before any
						// member was read, as
						// IsSceneItemInfoValid does
						// for name, class and
						// settings.
						//
						if (std::regex_search(
							    body,
							    std::regex(
								    R"((?:Is|Validate|Check)\w*\()" +
								    var +
								    R"([,)])")))
							continue;

						std::fprintf(
							stderr,
							"FAIL: %s::%s reads "
							"%s->%s(\"%s\") "
							"without checking "
							"that key's type -- "
							"HasKey answers for "
							"presence, not type, "
							"and the mismatch is "
							"std::terminate\n",
							file.c_str(),
							method.c_str(),
							owner.c_str(), t.getter,
							key.c_str());
						++violations;
					}
				}
			}
		}
	}

	check(examined >= 40,
	      "far fewer service methods were examined than this handler "
	      "hands values to; the definition scan broke");

	check(violations == 0,
	      "every service method a handler hands a raw page value to must "
	      "check that value's type, and its members', before reading "
	      "them");

	std::printf("    (%zu handler-to-service argument positions, %zu "
		    "service method definitions examined)\n",
		    handed.size(), examined);
}

static void check_every_stand_in_can_answer_the_handler_that_calls_it()
{
	const std::string source = strip_line_comments(
		slurp("streamelements/SEApiMessageHandler.cpp"));

	//
	// Whitespace removed rather than collapsed, as the other handler
	// invariants do it: a call site wraps across as many lines as
	// clang-format likes, and one that wrapped must not slip through.
	//
	std::string handler;

	handler.reserve(source.size());

	for (std::size_t i = 0; i < source.size(); ++i) {
		if (!std::isspace(static_cast<unsigned char>(source[i])))
			handler += source[i];
	}

	//
	// Every method name the handler passes `result` to. The call sites
	// wrap freely, so this runs on flattened source and walks the
	// argument list by hand: a regex cannot match nested parentheses,
	// and these arguments nest.
	//
	std::set<std::string> answersResult;

	const std::regex call(R"((\w+)\()");

	for (std::sregex_iterator it(handler.begin(), handler.end(), call),
	     last;
	     it != last; ++it) {
		const std::string name = (*it)[1].str();

		std::size_t at = static_cast<std::size_t>((*it).position()) +
				 (*it).length();
		int depth = 1;
		std::string args;

		while (at < handler.size() && depth) {
			const char c = handler[at];

			if (c == '(') {
				++depth;
			} else if (c == ')') {
				--depth;

				if (!depth)
					break;
			}

			args += c;
			++at;
		}

		if (args == "result" || args.compare(0, 7, "result,") == 0 ||
		    args.find(",result,") != std::string::npos ||
		    (args.size() >= 7 &&
		     args.compare(args.size() - 7, 7, ",result") == 0))
			answersResult.insert(name);
	}

	check(answersResult.size() >= 80,
	      "the handler must still be handing result to scores of service "
	      "methods; a much smaller number means this scan broke");

	//
	// Now the stand-ins. A definition is `... Name(params) ... { body }`,
	// and the ones that matter are those with a Record or a Respond in
	// them -- anything else is a constructor or a helper.
	//
	const char *const standIns[] = {"tests/fake_api_services.hpp",
					"tests/stub_concrete_services.cpp",
					"tests/stub_razer_wyvrn.cpp"};

	std::size_t examined = 0;
	std::size_t violations = 0;

	const std::regex definition(
		R"((\w+)\(([^)]*)\)[^{;]*\{([^{}]*(?:\{[^{}]*\}[^{}]*)*)\})");

	for (const char *const path : standIns) {
		const std::string text = strip_line_comments(slurp(path));

		for (std::sregex_iterator
			     it(text.begin(), text.end(), definition),
		     last;
		     it != last; ++it) {
			const std::string name = (*it)[1].str();
			const std::string params = (*it)[2].str();
			const std::string body = (*it)[3].str();

			if (body.find("Record(") == std::string::npos &&
			    body.find("Respond") == std::string::npos)
				continue;

			if (!answersResult.count(name))
				continue;

			++examined;

			if (body.find("Fill") == std::string::npos) {
				std::fprintf(
					stderr,
					"FAIL: the stand-in for %s only "
					"records the result the handler hands "
					"it, so nothing is ever written back "
					"and no test can assert that "
					"handler's reply\n",
					name.c_str());
				++violations;
				continue;
			}

			//
			// The by-value shape. Find the last
			// CefRefPtr<CefValue> parameter declared without a
			// `&`: if the body assigns the handle to it, that
			// write lands in a local.
			//
			std::string byValue;

			std::size_t from = 0;

			for (;;) {
				const std::size_t comma =
					params.find(',', from);
				const std::string p = params.substr(
					from, comma == std::string::npos
						      ? std::string::npos
						      : comma - from);

				if (p.find("CefRefPtr<CefValue>") !=
					    std::string::npos &&
				    p.find('&') == std::string::npos) {
					const std::size_t end =
						p.find_last_not_of(" \t\r\n");
					const std::size_t begin =
						p.find_last_of(" \t\r\n*", end);

					byValue = p.substr(
						begin == std::string::npos
							? 0
							: begin + 1,
						end - (begin == std::string::npos
							       ? 0
							       : begin));
				}

				if (comma == std::string::npos)
					break;

				from = comma + 1;
			}

			if (byValue.empty())
				continue;

			if (body.find("FillValueInPlace") != std::string::npos)
				continue;

			if (std::regex_search(
				    body, std::regex("FillValue\\([^)]*\\b" +
						     byValue + "\\b"))) {
				std::fprintf(
					stderr,
					"FAIL: the stand-in for %s takes its "
					"result by value and answers by "
					"assigning the handle, which writes "
					"into a local -- it has to mutate "
					"what the handle points at, as the "
					"real service does\n",
					name.c_str());
				++violations;
			}
		}
	}

	check(examined >= 90,
	      "the stand-ins must still cover scores of result-answering "
	      "methods; a much smaller number means the definition scan "
	      "broke, not that the fakes shrank");

	check(violations == 0,
	      "every stand-in for a method the handler hands result to must "
	      "be able to write that result back");
}

//
// --- Every source file ends with a newline.
//
// clang promotes -Wnewline-eof to an error under -Werror, so a file whose
// last line has no terminator fails the macOS build outright. MSVC does
// not warn at all, and that asymmetry is the whole point of putting this
// here: SEApiMessageHandlerBase.cpp was committed without one, built
// clean on Windows eleven times across this series, and then broke the
// first macOS build of stage 3 on a byte no editor shows.
//
// It belongs in the suite rather than only in CI, because the suite is
// what a Windows-only change can run before pushing, and it costs
// milliseconds.
//
static void check_every_source_file_ends_with_a_newline()
{
	const char *const dirs[] = {"/streamelements",
				    "/streamelements/SEUtils",
				    "/streamelements/updater",
				    "/streamelements/restore-script-host",
				    "/tests"};

	int scanned = 0;

	for (const char *const dir : dirs) {
		const std::string path = std::string(se_tests::kRepoRoot) + dir;

		std::error_code ec;
		std::filesystem::directory_iterator it(path, ec);

		check(!ec, (std::string("cannot read ") + dir +
			    " -- this invariant would then pass vacuously")
				   .c_str());

		for (std::filesystem::directory_iterator end; it != end && !ec;
		     it.increment(ec)) {
			const std::filesystem::path &p = it->path();
			const std::string ext = p.extension().string();

			if (ext != ".cpp" && ext != ".hpp" && ext != ".mm" &&
			    ext != ".c" && ext != ".h")
				continue;

			//
			// Binary, so the byte read is the file's own and
			// not something the text layer translated.
			//
			std::ifstream in(p.string(), std::ios::binary);

			if (!in)
				continue;

			in.seekg(0, std::ios::end);

			if (static_cast<std::streamoff>(in.tellg()) <= 0)
				continue;

			in.seekg(-1, std::ios::end);

			char last = 0;
			in.read(&last, 1);

			++scanned;

			if (last == '\n')
				continue;

			check(false,
			      (p.filename().string() +
			       " has no trailing newline -- clang makes "
			       "that an error under -Werror "
			       "(-Wnewline-eof), so the macOS build fails "
			       "on it while MSVC says nothing (CORE-757)")
				      .c_str());
		}
	}

	//
	// 237 files as of stage 3. A floor well under that catches a scan
	// that silently stopped finding anything.
	//
	check(scanned > 150,
	      "the trailing-newline scan found almost no files -- it would "
	      "then pass vacuously");
}

//
// --- `APPLE` is not a compiler define, and three guards were spelled with
// it.
//
// CMake sets APPLE as a *variable*; nothing in CMakeLists.txt passes it to
// the compiler, so `#ifdef APPLE` is false on every platform including
// macOS. Three sites had it, and the build stayed green past all of them
// because an undefined name in a preprocessor conditional is simply 0:
//
//   SEShellServices.cpp     the Finder reveal, so
//                           openFileLocationInHostFileManager answered
//                           false on macOS without doing anything
//   updater/updater.cpp     <unistd.h>, while the getpid() that needs it
//                           sits under a correctly spelled __APPLE__
//   SEBrowserWidget.hpp     QMacCocoaViewContainer and Cocoa/Cocoa.h,
//                           used by nothing, so that one was deleted
//
// Invisible to the compiler, to both ratchets and to a macOS build, which
// is exactly the shape that wants a source check. Comment-stripped first,
// because the two commits above describe the mistake in prose.
//
static void check_no_platform_guard_uses_the_bare_APPLE_macro()
{
	const char *const dirs[] = {"/streamelements",
				    "/streamelements/SEUtils",
				    "/streamelements/updater",
				    "/streamelements/restore-script-host",
				    "/tests"};

	//
	// APPLE as a whole word in a preprocessor conditional. `__APPLE__`
	// does not match, because \b sits between `_` and `A` only if the
	// preceding character is not a word character -- and `_` is one.
	//
	const std::regex bad(
		R"(#\s*(?:if|ifdef|ifndef|elif)\b[^\n]*\bAPPLE\b)");

	int scanned = 0;

	for (const char *const dir : dirs) {
		const std::string path = std::string(se_tests::kRepoRoot) + dir;

		std::error_code ec;
		std::filesystem::directory_iterator it(path, ec);

		check(!ec, (std::string("cannot read ") + dir +
			    " -- this invariant would then pass vacuously")
				   .c_str());

		for (std::filesystem::directory_iterator end; it != end && !ec;
		     it.increment(ec)) {
			const std::filesystem::path &p = it->path();
			const std::string ext = p.extension().string();

			if (ext != ".cpp" && ext != ".hpp" && ext != ".mm" &&
			    ext != ".c" && ext != ".h")
				continue;

			if (p.string().find("deps") != std::string::npos)
				continue;

			++scanned;

			const std::string src = strip_line_comments(
				slurp(std::string(dir).substr(1) + "/" +
				      p.filename().string()));

			if (count_matches(src, bad) == 0)
				continue;

			check(false,
			      (p.filename().string() +
			       " guards on the bare `APPLE` macro -- that is "
			       "a CMake variable, never passed to the "
			       "compiler, so the branch is dead on every "
			       "platform. Use __APPLE__ (CORE-757)")
				      .c_str());
		}
	}

	check(scanned > 150,
	      "the APPLE-guard scan found almost no files -- it would then "
	      "pass vacuously");
}

//
// --- A std::shared_mutex must not be acquired recursively.
//
// Four getters did: each took a shared_lock on its own m_mutex and then
// called a sibling that takes the same one.
//
//   SEVideoCompositionManager::GetVideoCompositionById(CefRefPtr<CefValue>)
//   SEAudioCompositionManager::GetAudioCompositionById(CefRefPtr<CefValue>)
//   SEOutputBase::SerializeOutput              -- twice, via IsActive()
//
// Recursive acquisition of a std::shared_mutex is undefined behaviour even
// for shared ownership, and on Windows it is concretely worse: MSVC backs
// it with an SRWLOCK, which Microsoft documents as non-recursive, so a
// writer arriving between the outer and inner acquisition deadlocks the
// inner one against a lock the same thread already holds. All three
// classes have writers -- Reset(), DeserializeComposition(), SetEnabled(),
// Start(), Stop(). They survived because the window is a few instructions
// wide.
//
// The fix is a lock-free *Internal() called under the lock the caller
// already holds, which is the shape SEOutputBase::StartInternal() was
// already using in the same file. So this pins the delegation rather than
// trying to re-derive reachability: each body must call the Internal one
// and must not call the public locking sibling.
//
// Not generalised to the whole tree deliberately. A tree-wide version
// needs class-scope resolution of the mutex member, because
// SECustomAudioComposition::m_mutex *shadows*
// SEAudioCompositionBase::m_mutex and a name-based scan reads
// SerializeComposition() calling GetName() as recursion when the two lock
// different mutexes. The standalone scanner that found these lives in the
// 2026-10-31 scratchpad as lockscan.py and reports those two as its only
// remaining hits.
//
static void check_no_shared_mutex_is_acquired_recursively()
{
	struct Site {
		const char *file;
		const char *marker;
		const char *internal;
		const char *locking_sibling;
	};

	//
	// Each: the body that holds the lock, the lock-free call it must
	// make, and the locking call it must not.
	//
	const Site sites[] = {
		{"streamelements/SEVideoCompositionManager.hpp",
		 "GetVideoCompositionById(CefRefPtr<CefValue> input)",
		 "GetObsNativeVideoCompositionInternal(",
		 "GetObsNativeVideoComposition("},
		{"streamelements/SEAudioCompositionManager.hpp",
		 "GetAudioCompositionById(CefRefPtr<CefValue> input)",
		 "GetObsNativeAudioCompositionInternal(",
		 "GetObsNativeAudioComposition("},
		{"streamelements/SEOutput.cpp",
		 "void SEOutputBase::SerializeOutput(", "IsActiveInternal(",
		 "IsActive("},
	};

	for (const Site &site : sites) {
		const std::string src = strip_line_comments(slurp(site.file));

		const std::string body = function_body(src, site.marker);

		check(!body.empty(),
		      (std::string("recursive shared_mutex: ") + site.marker +
		       " not found in " + site.file +
		       " -- this check would then pass vacuously (CORE-757)")
			      .c_str());

		if (body.empty())
			continue;

		check(body.find(site.internal) != std::string::npos,
		      (std::string("recursive shared_mutex: ") + site.marker +
		       " must call " + site.internal +
		       ") -- the lock-free body -- while it holds m_mutex "
		       "(CORE-757)")
			      .c_str());

		//
		// Substring, not regex: these names end in `(`, which would
		// open a group. It also makes the prefix problem disappear
		// -- "IsActive(" cannot occur inside "IsActiveInternal(",
		// because the character after the prefix is `I` and not `(`.
		//
		std::size_t sibling_hits = 0;

		for (std::size_t at = body.find(site.locking_sibling);
		     at != std::string::npos;
		     at = body.find(site.locking_sibling, at + 1))
			++sibling_hits;

		check(sibling_hits == 0,
		      (std::string("recursive shared_mutex: ") + site.marker +
		       " calls the locking " + site.locking_sibling +
		       ") while already holding m_mutex -- acquiring a "
		       "std::shared_mutex recursively is undefined "
		       "behaviour, and MSVC's SRWLOCK deadlocks on it "
		       "(CORE-757)")
			      .c_str());
	}
}

//
// --- No libobs transition call may run while m_currentSceneMutex is held.
//
// Same hazard as the check above -- a std::shared_mutex acquired
// recursively on one thread -- but invisible to it, because the recursion
// does not pass through any call this source can see. It leaves through
// libobs and comes back in through a signal handler:
//
//   SECustomVideoComposition::SetCurrentScene
//     holds unique_lock(m_currentSceneMutex)
//     -> obs_transition_start -> obs_transition_set
//        -> signal_handler_signal("transition_stop")      [SYNCHRONOUS]
//          -> handle_transition_stop
//            -> SECustomVideoComposition::GetCurrentSceneRef
//              -> shared_lock(m_currentSceneMutex)        [PARKS FOR EVER]
//
// libobs emits "transition_stop" from obs_transition_set() on the calling
// thread whenever a transition is already active
// (obs-source-transition.c). MSVC backs std::shared_mutex with an SRWLOCK
// that Microsoft documents as non-recursive, so the nested acquire never
// returns: the OBS UI thread is gone, with no shutdown and no trace dump.
//
// Reproduced live 2026-11-04 by switching scenes on an SE.Live canvas whose
// transition was a stinger -- the stinger branch starts the transition
// twice, so the second call always finds one active. Any transition type
// reaches it given two scene changes inside one transition's duration.
//
// The rule is therefore about the LOCK SCOPE and not about stingers: read
// m_currentScene out under the lock, release it, then talk to libobs.
//
static std::string scope_from(const std::string &src, std::size_t from)
{
	int depth = 0;

	for (std::size_t i = from; i < src.size(); ++i) {
		if (src[i] == '{') {
			++depth;
		} else if (src[i] == '}') {
			if (depth == 0)
				return src.substr(from, i - from);

			--depth;
		}
	}

	return src.substr(from);
}

static void check_no_transition_call_runs_under_the_current_scene_lock()
{
	const std::string src = strip_line_comments(
		slurp("streamelements/SEVideoComposition.cpp"));

	//
	// Every lock on this mutex is constructed through decltype, in both
	// polarities, so these two markers find the constructions and cannot
	// match the member's own declaration.
	//
	const char *const markers[] = {
		"std::shared_lock<decltype(m_currentSceneMutex)>",
		"std::unique_lock<decltype(m_currentSceneMutex)>",
	};

	std::size_t sites = 0;

	for (const char *marker : markers) {
		for (std::size_t at = src.find(marker); at != std::string::npos;
		     at = src.find(marker, at + 1)) {
			++sites;

			const std::string scope = scope_from(src, at);

			check(scope.find("obs_transition_") ==
				      std::string::npos,
			      (std::string("a libobs transition call runs "
					   "while m_currentSceneMutex is held, "
					   "in the scope opened by `") +
			       marker +
			       "` -- obs_transition_set() emits "
			       "\"transition_stop\" synchronously when a "
			       "transition is active, and "
			       "handle_transition_stop() re-enters that mutex "
			       "through GetCurrentSceneRef(), which deadlocks "
			       "the OBS UI thread. Read the current scene out "
			       "under the lock, release it, then call libobs.")
				      .c_str());
		}
	}

	//
	// Non-vacuity: six lock sites in this file today. If a rename stops
	// the markers matching, the loop above would pass by finding nothing.
	//
	check(sites >= 5,
	      "expected at least 5 m_currentSceneMutex lock sites in "
	      "SEVideoComposition.cpp; the markers no longer match, so the "
	      "transition-under-lock check is vacuous");
}

//
// --- A SETRACE-counted reference must be given back to the counter.
//
// Several getters hand out an owned reference and annotate the acquire:
// their body is `return SETRACE_ADDREF(obs_..._get_ref(x));`. The callers
// all park that reference in an OBS*AutoRelease, whose destructor releases
// the obs reference but is NOT annotated -- so the acquire has to be paired
// explicitly, in one of the two spellings this tree uses:
//
//   OBSSceneAutoRelease s = SETRACE_AUTODECREF(c->GetCurrentSceneRef());
//
//   OBSSceneAutoRelease s = c->GetCurrentSceneRef();
//   SETRACE_DECREF(s.Get());
//
// Miss it and the obs refcount is still correct -- nothing leaks -- but
// `reference count balance = N` at shutdown reports a leak that is not
// there. That is worse than it sounds: the balance line is the only
// leak signal this plug-in has, and a false positive makes every reading
// of it worthless.
//
// It happened: DeserializeObsTransition() took GetExistingObsTransition()'s
// counted reference into an OBSSourceAutoRelease and never paired it, so
// the balance grew by one for every successful transition change on the OBS
// main canvas. Two end-to-end runs reported 3 and 2, which was read as a
// streaming leak for most of a day -- the mode-2 per-pointer dump is what
// finally named the site. A scan of the other eight call sites of these
// getters found all eight correctly paired, seven of them in the
// second spelling above, which is why this check accepts both.
//
static void check_counted_references_are_given_back_to_the_counter()
{
	const char *const files[] = {
		"streamelements/SEUtils/SEObsEncoderUtils.cpp",
		"streamelements/SEVideoComposition.cpp",
		"streamelements/SEVideoComposition.hpp",
		"streamelements/SEObsSceneManager.cpp",
		"streamelements/SEOutput.cpp",
	};

	//
	// Getters whose body returns SETRACE_ADDREF(...), so the caller owns
	// a counted reference.
	//
	const char *const getters[] = {
		"GetExistingObsTransition",
		"GetCurrentSceneRef",
		"GetSceneByIdRef",
		"GetSceneByNameRef",
		"GetTransitionRef",
		"GetRootSceneRef",
		"GetOutput",
	};

	std::size_t sites = 0;

	for (const char *file : files) {
		const std::size_t sites_before = sites;
		const std::string src = strip_line_comments(slurp(file));

		std::string flat;
		flat.reserve(src.size());

		for (std::size_t i = 0; i < src.size(); ++i) {
			if (std::isspace(static_cast<unsigned char>(src[i]))) {
				if (!flat.empty() && flat.back() != ' ')
					flat += ' ';
			} else {
				flat += src[i];
			}
		}

		for (const char *getter : getters) {
			const std::string needle = std::string(getter) + "(";

			for (std::size_t at = flat.find(needle);
			     at != std::string::npos;
			     at = flat.find(needle, at + 1)) {
				//
				// Only the shape that parks the reference in an
				// auto-release local; a `return
				// SETRACE_ADDREF(...)` definition or an
				// argument pass-through is not this check's
				// business.
				//
				const std::size_t line_start =
					flat.rfind(';', at) == std::string::npos
						? 0
						: flat.rfind(';', at) + 1;
				const std::string stmt = flat.substr(
					line_start, at - line_start);

				if (stmt.find("AutoRelease") ==
					    std::string::npos ||
				    stmt.find('=') == std::string::npos)
					continue;

				++sites;

				//
				// The window covers the assignment itself and
				// the statement after it, which is where the
				// second spelling puts its decrement.
				//
				const std::string window = flat.substr(
					line_start,
					std::min<std::size_t>(
						260, flat.size() - line_start));

				check(window.find("SETRACE_AUTODECREF") !=
						      std::string::npos ||
					      window.find("SETRACE_DECREF") !=
						      std::string::npos,
				      (std::string("a SETRACE-counted "
						   "reference from ") +
				       getter +
				       "() is parked in an OBS*AutoRelease "
				       "without being handed back to the "
				       "counter, in " +
				       file +
				       " -- the obs refcount stays correct, "
				       "but `reference count balance` at "
				       "shutdown will report a leak that is "
				       "not there. Pair it with "
				       "SETRACE_AUTODECREF(...) or a "
				       "following SETRACE_DECREF(x.Get()).")
					      .c_str());
			}
		}

		//
		// Per file, not just in total: a global floor lets a rename in
		// one file hide every site it had while the others keep the
		// count above the line. SEObsEncoderUtils.cpp is exempt
		// because its only site separates the declaration from the
		// assignment, which this scan deliberately does not chase --
		// it is pinned by name in the table below instead.
		//
		if (std::string(file) !=
		    "streamelements/SEUtils/SEObsEncoderUtils.cpp") {
			check(sites > sites_before,
			      (std::string("no counted-reference call site "
					   "found in ") +
			       file +
			       " -- it had some, so the scan has stopped "
			       "matching the shape and is now vacuous for "
			       "this file")
				      .c_str());
		}
	}

	//
	// Non-vacuity: nine such sites across these files today.
	//
	check(sites >= 8,
	      "expected at least 8 counted-reference call sites across the "
	      "composition, scene and output sources; the scan found fewer, "
	      "so it is no longer looking at the right shape");

	//
	// Two sites the scan above cannot reach, pinned by name. The scan
	// requires the auto-release type and the assignment to sit in one
	// statement; both of these separate the declaration from the
	// assignment, or take the reference without one at all -- and they are
	// the two that were actually wrong, so they are worth naming rather
	// than generalising the scan until it is noisy enough to be deleted.
	//
	struct Site {
		const char *file;
		const char *must_contain;
		const char *must_not_contain;
		const char *why;
	};

	//
	// These needles have ALL whitespace removed, not collapsed, and are
	// matched against source with all whitespace removed. Collapsing to
	// single spaces is not enough: clang-format decides on its own
	// whether the call below fits on one line, and the first version of
	// this check broke the moment the formatter joined it -- a reflow
	// must not be able to turn a passing invariant into a failing one.
	//
	const Site named[] = {
		{"streamelements/SEUtils/SEObsEncoderUtils.cpp",
		 "SETRACE_AUTODECREF(GetExistingObsTransition(id));",
		 "transition=GetExistingObsTransition(id);",
		 "DeserializeObsTransition() must hand back the counted "
		 "reference GetExistingObsTransition() gave it; without this "
		 "the shutdown balance grows by one for every transition "
		 "change on the OBS main canvas, reporting a leak that is not "
		 "there"},
		{"streamelements/SEOutput.cpp",
		 "OBSOutputAutoReleaseoutput=self->GetOutput();",
		 "if(!self->GetOutput())",
		 "SECustomReplayBufferOutput::handle_output_saved() must "
		 "acquire the output once and hold it; calling GetOutput() "
		 "for a null test and again as an argument leaks two "
		 "obs_output references per replay-buffer save"},
	};

	for (const Site &site : named) {
		const std::string src = strip_line_comments(slurp(site.file));

		std::string flat;
		flat.reserve(src.size());

		for (std::size_t i = 0; i < src.size(); ++i) {
			if (!std::isspace(static_cast<unsigned char>(src[i])))
				flat += src[i];
		}

		check(flat.find(site.must_contain) != std::string::npos,
		      (std::string(site.file) + ": " + site.why).c_str());

		check(flat.find(site.must_not_contain) == std::string::npos,
		      (std::string(site.file) +
		       ": the unpaired form is back -- " + site.why)
			      .c_str());
	}

	//
	// And the shape that was actually wrong, which neither the scan above
	// nor the named sites could see: a bare call whose result is discarded.
	//
	// The scan at the top of this function says so in its own comment --
	// it inspects only `...AutoRelease x = Getter()`, because "an argument
	// pass-through is not this check's business". True of the sites it was
	// written for, false of the mistake that was made:
	// TriggerSaveReplayBuffer() called GetOutput() once for a null test and
	// again as an argument, leaking two obs_output references per replay
	// save, and the check that exists to stop exactly that stayed green
	// (CORE-4678).
	//
	// Classified by the character in front of the call, on
	// whitespace-stripped source. Every legitimate site across these five
	// files is preceded by `=` (parked in a local), `->` or `.` (a call on
	// an object), `::` or `*` (a definition or a declaration), `return`
	// (ownership handed straight on), or the `(` of a SETRACE wrapper. Only
	// two were preceded by `!` or by the `(` of anything else, and both
	// were the defect -- so the rule is the classification itself rather
	// than a list of names.
	//
	std::size_t calls = 0;

	for (const char *file : files) {
		const std::string src = strip_line_comments(slurp(file));

		std::string flat;
		flat.reserve(src.size());

		for (std::size_t i = 0; i < src.size(); ++i) {
			if (!std::isspace(static_cast<unsigned char>(src[i])))
				flat += src[i];
		}

		for (const char *getter : getters) {
			const std::string needle = std::string(getter) + "(";

			for (std::size_t at = flat.find(needle);
			     at != std::string::npos;
			     at = flat.find(needle, at + 1)) {
				++calls;

				if (at == 0)
					continue;

				const char pre = flat[at - 1];

				check(pre != '!',
				      (std::string(
					       "a SETRACE-counted reference from ") +
				       getter +
				       "() is taken for a null test and then dropped, in " +
				       file +
				       " -- park it in an OBS*AutoRelease once and test that local instead")
					      .c_str());

				if (pre != '(')
					continue;

				//
				// The identifier in front of that `(`. A SETRACE
				// wrapper is the one legitimate enclosing call:
				// anything else receives the reference and has no
				// way to give it back.
				//
				const std::size_t id_end = at - 1;
				std::size_t id_begin = id_end;

				while (id_begin > 0 &&
				       (std::isalnum(static_cast<unsigned char>(
						flat[id_begin - 1])) ||
					flat[id_begin - 1] == '_'))
					--id_begin;

				const std::string enclosing = flat.substr(
					id_begin, id_end - id_begin);

				check(enclosing == "SETRACE_ADDREF" ||
					      enclosing ==
						      "SETRACE_AUTODECREF" ||
					      enclosing == "SETRACE_DECREF",
				      (std::string(
					       "a SETRACE-counted reference from ") +
				       getter + "() is passed straight into " +
				       (enclosing.empty()
						? std::string("an expression")
						: enclosing) +
				       "() and never handed back, in " + file +
				       " -- park it in an OBS*AutoRelease and pass that local instead")
					      .c_str());
			}
		}
	}

	//
	// 58 of them after CORE-4678. A rename that stopped matching would
	// otherwise make the rule above silently vacuous.
	//
	check(calls >= 50,
	      "expected at least 50 counted-getter call sites across the composition, scene and output sources; fewer were found, so the bare-call rule is no longer looking at the right shape");
}

//
// --- A contract's default arguments must match its implementation's.
//
// Three methods on the ISE* contracts carry default arguments:
// ISEObsApiTransactionManager::Create, ISESessionManager::Reset and
// ISEStatePersistence::PersistState. Each is declared with its defaults
// twice -- once on the interface, once on the concrete override -- and
// that duplication is deliberate but dangerous.
//
// Deliberate, because both static types are called without the argument. A
// handler calls PersistState() through ISEStatePersistence; SEWidgetManager
// holds the concrete class weakly for its two deferred saves and calls
// PersistState() too. A derived declaration without the default would hide
// the base's and break the second; dropping the default from the interface
// would mean editing some two dozen handler bodies, which part 2 exists to
// avoid.
//
// Dangerous, because a default argument is bound at the CALL SITE from the
// STATIC type. If the two copies ever disagree, the same call means two
// different things depending on which handle it goes through, and nothing
// in the compiler says so -- no warning, no error, no runtime symptom
// except a layout that saves when it should not.
//
// So the duplication is allowed and pinned. Derived generally rather than
// from a list of three, because the next interface to gain a default would
// otherwise be unguarded.
//
static void check_contract_default_arguments_agree_with_their_overrides()
{
	const std::string dir =
		std::string(se_tests::kRepoRoot) + "/streamelements";

	//
	// `virtual <stuff> Name(<params>) = 0;` on flattened source, where
	// <params> contains a default. Non-greedy so a parameter list cannot
	// swallow the next declaration.
	//
	//
	// Read from source that still HAS its whitespace. Flattening first
	// destroys the boundary between the return type and the name --
	// `virtual void Reset(` becomes `virtualvoidReset(` and the name
	// capture picks up the tail of the return type. Only the parameter
	// list gets flattened, and only for the comparison.
	//
	const std::regex decl(
		R"(virtual\s[\w:<>,&*\s]+?\b(\w+)\s*\(([^;{]*)\)\s*=\s*0\s*;)");

	//
	// Whitespace out, so a declaration wrapped across lines by
	// clang-format compares equal to the same one wrapped differently --
	// which these two always are, the interface and the implementation
	// having different indentation.
	//
	auto flatten = [](const std::string &s) {
		std::string out;
		out.reserve(s.size());

		for (char c : s) {
			if (!std::isspace(static_cast<unsigned char>(c)))
				out += c;
		}

		return out;
	};

	//
	// One parameter per element, split on top-level commas. Angle
	// brackets count here -- CefRefPtr<CefValue> is the common case --
	// and unlike the service-argument gate there is no `->` in a
	// parameter list to confuse a `>` for nesting.
	//
	auto params_of = [](const std::string &s) {
		std::vector<std::string> out;
		std::string cur;
		int depth = 0;

		for (char c : s) {
			if (c == '(' || c == '[' || c == '<')
				++depth;
			else if (c == ')' || c == ']' || c == '>')
				--depth;

			if (c == ',' && depth == 0) {
				out.push_back(cur);
				cur.clear();
				continue;
			}

			cur += c;
		}

		if (!cur.empty())
			out.push_back(cur);

		return out;
	};

	int checked = 0;

	std::error_code ec;
	std::filesystem::directory_iterator it(dir, ec);

	check(!ec, "cannot read streamelements/ -- the contract default "
		   "argument check would then pass vacuously");

	for (std::filesystem::directory_iterator end; it != end && !ec;
	     it.increment(ec)) {
		const std::filesystem::path &p = it->path();
		const std::string name = p.filename().string();

		if (name.rfind("ISE", 0) != 0 || p.extension() != ".hpp")
			continue;

		//
		// The implementation is the same name without the leading I,
		// which is the convention every one of these follows.
		//
		const std::string impl = name.substr(1);

		if (!std::filesystem::exists(dir + "/" + impl))
			continue;

		const std::string iface_src =
			strip_line_comments(slurp("streamelements/" + name));
		const std::string impl_src =
			strip_line_comments(slurp("streamelements/" + impl));

		for (std::sregex_iterator
			     m(iface_src.begin(), iface_src.end(), decl),
		     last;
		     m != last; ++m) {
			const std::string method = (*m)[1].str();
			const std::string params = flatten((*m)[2].str());

			if (params.find('=') == std::string::npos)
				continue;

			++checked;

			//
			// The override's parameter list, by the same shape.
			//
			const std::regex over(
				R"(\b)" + method +
				R"(\s*\(([^;{]*)\)\s*override\s*;)");

			std::smatch o;

			if (!std::regex_search(impl_src, o, over)) {
				check(false,
				      (impl + " does not declare " + method +
				       "(...) override, but " + name +
				       " gives it a default argument "
				       "(CORE-757)")
					      .c_str());
				continue;
			}

			//
			// The rule is "may omit, must not contradict".
			//
			// An override that declares no default cannot be
			// called without the argument at all, so it fails
			// loudly at compile time rather than quietly meaning
			// something else -- ISEHotkeyManager and
			// SEHotkeyManager are in exactly that state, and it
			// is safe. Two DIFFERENT defaults are the hazard,
			// because then the same call site means one thing
			// through the contract and another through the
			// concrete handle, with nothing to say so.
			//
			const std::vector<std::string> want = params_of(params);
			const std::vector<std::string> got =
				params_of(flatten(o[1].str()));

			check(want.size() == got.size(),
			      (name + "::" + method + " takes " +
			       std::to_string(want.size()) +
			       " parameter(s) and its override in " + impl +
			       " takes " + std::to_string(got.size()) +
			       " (CORE-757)")
				      .c_str());

			if (want.size() != got.size())
				continue;

			for (std::size_t i = 0; i < want.size(); ++i) {
				const auto we = want[i].find('=');
				const auto ge = got[i].find('=');

				check(want[i].substr(0, we) ==
					      got[i].substr(0, ge),
				      (name + "::" + method + " parameter " +
				       std::to_string(i + 1) +
				       " differs from its override in " + impl +
				       ": '" + want[i] + "' vs '" + got[i] +
				       "' (CORE-757)")
					      .c_str());

				if (we == std::string::npos ||
				    ge == std::string::npos)
					continue;

				check(want[i].substr(we) == got[i].substr(ge),
				      (name + "::" + method + " parameter " +
				       std::to_string(i + 1) +
				       " has a DIFFERENT default argument in " +
				       impl + ": '" + want[i].substr(we) +
				       "' vs '" + got[i].substr(ge) +
				       "'. A default is bound from the static "
				       "type at the call site, so the same "
				       "call would mean two different things "
				       "depending on which handle it went "
				       "through -- silently (CORE-757)")
					      .c_str());
			}
		}
	}

	//
	// Four: Create, Reset, PersistState and -- found by this check rather
	// than known beforehand -- SerializeHotkeyBindings, which predates
	// the three and whose override declares no default at all. A hand
	// grep for defaults missed it because the declaration is wrapped
	// across two lines, which is the argument for deriving this from
	// source instead of from a list.
	//
	// A floor, so a regex that stops matching reports itself instead of
	// passing.
	//
	check(checked >= 4,
	      "the contract default-argument scan found fewer than the four "
	      "known defaulted methods -- it would then pass vacuously");
}

//
// --- The dispatch gate opens before the first browser widget exists.
//
// services->ready is what SEApiMessageHandlerBase::IsPluginInitialized()
// tests, and a message arriving while it is false is answered with
// `return true` -- reported as handled, nothing registered, no window.host
// built. MSG_ON_CONTEXT_CREATED arrives once per page context and nothing
// re-sends it or polls, so a page that lands in that window keeps a live
// websocket with no host API on it for the life of that context.
//
// It used to be set at the very end of Initialize(), about 120 lines after
// the docks, workers and on-boarding central widget are created. Nothing
// was ever observed landing in that window, because CEF takes seconds to
// get a page connected and the window is a fraction of a millisecond --
// the protection was latency, not ordering.
//
// Moving the flag above widget creation makes it ordering, and the
// guarantee is only as good as the statement order, which is exactly the
// kind of thing a later edit undoes without noticing. Hence this check.
//
// THE PREMISE, pinned by the second half below, because the whole argument
// rests on it: every client of the websocket API server is one of our own
// browser widgets. If something else could connect -- an obs-browser
// source, an external process -- then "no widget yet" would not mean "no
// client yet", and the flag's position would guarantee nothing.
//
static void check_the_dispatch_gate_opens_before_the_first_browser_widget()
{
	const std::string cpp =
		strip_line_comments(slurp("streamelements/SEMain.cpp"));

	const std::string init = function_body(cpp, "void SEMain::Initialize");

	check(!init.empty(), "cannot find SEMain::Initialize -- this invariant "
			     "would then pass vacuously (CORE-757)");

	if (init.empty())
		return;

	const std::size_t gate = init.find("ready = true");

	//
	// The two branches that build the first browser widgets: the regular
	// path restores the docks and background workers, the on-boarding
	// path pushes the central widget through the session reset.
	//
	const std::size_t restore = init.find("RestoreState()");
	const std::size_t onboarding = init.find("Reset(false)");

	check(gate != std::string::npos,
	      "Initialize() no longer sets services->ready -- this invariant "
	      "needs updating (CORE-757)");

	check(restore != std::string::npos,
	      "Initialize() no longer calls RestoreState() -- this invariant "
	      "needs updating (CORE-757)");

	check(onboarding != std::string::npos,
	      "Initialize() no longer calls Reset(false) for on-boarding -- "
	      "this invariant needs updating (CORE-757)");

	if (gate == std::string::npos || restore == std::string::npos ||
	    onboarding == std::string::npos)
		return;

	check(gate < onboarding && gate < restore,
	      "services->ready must be set BEFORE the block that creates the "
	      "docks, the background workers and the on-boarding central "
	      "widget. Those widgets are this websocket server's only "
	      "clients, so setting it first is what makes it impossible for "
	      "a page to ever find it false -- and a page that does gets no "
	      "window.host for the life of its context, because "
	      "context-created arrives once and nothing retries (CORE-757)");

	//
	// The premise. Both are single-site today, and both have to stay
	// that way for the ordering above to mean anything:
	//
	//   RegisterMessageHandler -- becoming a client of the server
	//   setStartupScript       -- receiving the shim that builds
	//                             window.host and knows the port
	//
	// A second caller of either is not necessarily wrong, but it is a
	// new kind of client, and whoever adds one has to re-answer "can
	// this connect before Initialize() reaches the gate?".
	//
	struct Premise {
		const char *call;
		const char *why;
	};

	const Premise premises[] = {
		{"RegisterMessageHandler(", "registers a websocket API client"},
		{"setStartupScript(",
		 "injects the shim that builds window.host"},
	};

	for (const Premise &p : premises) {
		int callers = 0;

		const char *const files[] = {
			"streamelements/SEBrowserWidget.cpp",
			"streamelements/SEBrowserWidgetManager.cpp",
			"streamelements/SEWidgetManager.cpp",
			"streamelements/SEWorkerManager.cpp",
			"streamelements/SEPopupWindowManager.cpp",
			"streamelements/SEBrowserDialog.cpp",
			"streamelements/SENativeObsUIControlsManager.cpp",
			"streamelements/SEMain.cpp",
		};

		for (const char *const file : files) {
			const std::string src =
				strip_line_comments(slurp(file));

			for (std::size_t at = src.find(p.call);
			     at != std::string::npos;
			     at = src.find(p.call, at + 1)) {
				//
				// The declaration in a header is not a call;
				// these are all .cpp files, so any occurrence
				// outside a comment is one.
				//
				++callers;
			}
		}

		check(callers == 1,
		      (std::string("exactly one site may call ") + p.call +
		       ") -- it " + p.why +
		       ", and the dispatch-gate ordering above is only sound "
		       "while our own browser widgets are the server's only "
		       "clients. Found " +
		       std::to_string(callers) +
		       ". A new one is not necessarily wrong, but it has to "
		       "re-answer whether it can connect before Initialize() "
		       "reaches the gate (CORE-757)")
			      .c_str());
	}
}

// --- The Windows module must be packaged where the installer reads it.
//
// OBS 33.0.0 moved every in-tree MODULE_LIBRARY (upstream 4ab64d00d,
// "cmake: Change name of core module output directory"): the binary to
// core/<module>/ and its data from data/obs-plugins/<module> to
// core/<module>/data beside it. That is right for a module built *into*
// OBS and wrong for us -- SE.Live ships as a third-party plugin, and OBS
// 33 loads those from its third-party roots. CMakeLists.txt keeps the
// rundir and CI zip in the existing layout. NSIS reads that layout
// once as an input contract and installs to the two runtime layouts.
//
// This is pinned here because nothing else can catch it. The windows
// job's artifact upload is gated on `github.event_name != 'pull_request'`
// and the installer downloads one mutable "latest" path, so
// build-installer on a PR packages whatever master last published --
// never the PR's own output. Every pre-merge run of the OBS 33.0.1 pin
// therefore validated the *old* 32.x artifact against the new workflow
// and passed; the break appeared only once master itself overwrote the
// bucket. A green installer check on a PR says nothing about that PR.
//
static void check_the_windows_module_is_packaged_where_the_installer_reads_it()
{
	auto cmake = slurp("CMakeLists.txt");

	// Anchored on the copy of the module itself, because the three
	// crash-runtime copies above it already name this destination --
	// matching the path alone would pass with the module left under
	// core/, which is the exact failure being pinned.
	std::regex dll(
		R"([$]<TARGET_FILE:obs-streamelements-core>"\s*"[^"]*rundir/[$]<CONFIG(URATION)?>/obs-plugins/[$][{]BITS[}]bit)");

	std::regex pdb(
		R"([$]<TARGET_PDB_FILE:obs-streamelements-core>"\s*"[^"]*rundir/[$]<CONFIG(URATION)?>/obs-plugins/[$][{]BITS[}]bit)");

	std::regex data(
		R"(copy_directory\s*"[^"]*/data"\s*"[^"]*rundir/[$]<CONFIG(URATION)?>/data/obs-plugins/obs-streamelements-core")");

	// And the 33.x location has to be removed, not merely duplicated
	// away from: obs-module.c skips a module already loaded under the
	// same name, so shipping both copies would load one and report the
	// other as skipped, with enumeration order deciding which -- and
	// the zip would carry the whole data tree twice.
	std::regex removed(
		R"(-E\s+rm\s+-rf\s*"[^"]*rundir/[$]<CONFIG(URATION)?>/core/obs-streamelements-core")");

	check(count_matches(cmake, dll) == 1,
	      "packaging: CMakeLists.txt must copy the module binary into "
	      "rundir/<cfg>/obs-plugins/64bit -- main.nsi reads the DLL from "
	      "there, and OBS 33 leaves it under core/<module>/ instead");

	check(count_matches(cmake, pdb) == 1,
	      "packaging: CMakeLists.txt must copy the module PDB into "
	      "rundir/<cfg>/obs-plugins/64bit, beside the DLL -- main.nsi "
	      "reads it from there and the crash handlers need it uploaded");

	check(count_matches(cmake, data) == 1,
	      "packaging: CMakeLists.txt must copy the module data into "
	      "rundir/<cfg>/data/obs-plugins/obs-streamelements-core -- OBS 33 "
	      "puts it under core/<module>/data, which main.nsi does not read, "
	      "and an empty File /r source aborts NSIS outright");

	check(count_matches(cmake, removed) == 1,
	      "packaging: CMakeLists.txt must remove "
	      "rundir/<cfg>/core/obs-streamelements-core after relocating it, "
	      "so the zip carries exactly one copy of the module");
}

// --- The two docs sites draw their figures with the same stylesheet, and
// it exists twice because it has to.
//
// docs/architecture/ and docs/analytics/ are two MkDocs sites, and a site
// can only reference files inside its own `docs_dir` -- `extra_css` with
// `../architecture/assets/diagrams.css` is not a path MkDocs will resolve,
// and `strict: true` turns that into a build failure rather than a missing
// stylesheet. So the file is a copy.
//
// A copy drifts. The figures in both trees use the same class vocabulary
// (se-box, se-id, se-edge, se-head and the rest), so an edit to one copy
// silently changes how one site draws and not the other -- and nothing
// about a figure's source says which stylesheet it got. Equality is the
// cheapest way to keep that from happening quietly: whoever changes the
// palette has to change both, which is exactly the intent.
//
// Byte-for-byte, read in binary, because the point is that the two files
// are interchangeable -- a difference of line endings alone would still be
// two files to keep in step.
static void check_the_diagram_stylesheets_stay_identical()
{
	const char *const paths[] = {"docs/architecture/assets/diagrams.css",
				     "docs/analytics/assets/diagrams.css"};

	std::string contents[2];

	for (int i = 0; i < 2; ++i) {
		const std::string full =
			std::string(se_tests::kRepoRoot) + "/" + paths[i];

		std::ifstream in(full, std::ios::binary);

		check(static_cast<bool>(in),
		      (std::string("cannot open ") + paths[i] +
		       " -- both docs sites reference it as extra_css, so a "
		       "missing copy is a broken figure on one of them")
			      .c_str());

		if (!in)
			return;

		std::stringstream ss;
		ss << in.rdbuf();
		contents[i] = ss.str();
	}

	// Non-vacuity: two empty reads would compare equal.
	check(contents[0].size() > 1000,
	      "docs/architecture/assets/diagrams.css is implausibly short -- "
	      "this invariant would then pass on two near-empty files");

	check(contents[0] == contents[1],
	      "the two diagrams.css copies have diverged: "
	      "docs/analytics/assets/diagrams.css must stay a byte-for-byte "
	      "copy of docs/architecture/assets/diagrams.css, because both "
	      "docs sites draw figures with the same classes and a MkDocs "
	      "site cannot reference a file outside its own docs_dir");
}

//
// CORE-4627 / SELIVE-1M. A video_t belongs to a canvas mix, and
// obs_reset_video() frees every mix. Worse, it only clears and rebuilds the
// canvases its reset path can reach, and it cannot reach a PRIVATE one:
// obs_free_canvas_mixes() (libobs/obs-canvas.c) and restore_canvases()
// (libobs/obs.c) walk obs->data.canvases -- a table built with the hh_uuid
// handle -- using the hh handle, which a private canvas is never added to.
// Measured live: our three private canvases kept byte-identical canvas->mix
// pointers while the mix count dropped from 7 to 4, and making one canvas
// named (the only variable changed) made OBS restore it correctly.
//
// Two rules follow. This pins the first: nothing may keep a video_t, because
// the one it kept is freed. Caching one is how SELIVE-1M handed NVENC freed
// memory, where init_encoder_base divides by voi->fps_den. The second rule --
// rebuild the canvas's mix when OBS resets video -- is pinned by the
// non-vacuity checks at the end.
//
static void check_no_video_output_handle_is_cached()
{
	const char *const dirs[] = {"/streamelements",
				    "/streamelements/SEUtils"};

	int scanned = 0;
	std::string offenders;

	for (const char *const dir : dirs) {
		const std::string path = std::string(se_tests::kRepoRoot) + dir;

		std::error_code ec;
		std::filesystem::directory_iterator it(path, ec);

		check(!ec, (std::string("cannot read ") + dir +
			    " -- this invariant would then pass vacuously")
				   .c_str());

		for (std::filesystem::directory_iterator end; it != end && !ec;
		     it.increment(ec)) {
			const std::filesystem::path &p = it->path();
			const std::string ext = p.extension().string();

			if (ext != ".cpp" && ext != ".hpp" && ext != ".mm")
				continue;

			const std::string rel = std::string(dir).substr(1) +
						"/" + p.filename().string();

			std::string src;

			if (!try_slurp(rel, src))
				continue;

			++scanned;

			//
			// Members only. A video_t that arrives as a parameter
			// is fine -- it is used and dropped; this tree names
			// those video/resolveVideo, never m_*.
			//
			const std::string stripped = strip_line_comments(src);

			for (const char *needle :
			     {"video_t *m_", "video_t* m_", "video_t *  m_"}) {
				if (stripped.find(needle) != std::string::npos)
					offenders += rel + " ";
			}
		}
	}

	check(scanned > 20,
	      "scanned implausibly few sources -- this invariant would then "
	      "pass vacuously");

	check(offenders.empty(),
	      (std::string("a video_t is cached in a member: ") + offenders +
	       "-- obs_reset_video() frees the mix that owns it and never "
	       "rebuilds a private canvas's, so a stored handle dangles for "
	       "the rest of the process. Resolve it at the point of use "
	       "instead, and rebuild the canvas on canvas_video_reset")
		      .c_str());

	//
	// The second rule, and the non-vacuity for the first: reading live
	// from the canvas is only safe because the composition rebuilds the
	// mix when OBS resets video. Without the rebuild, obs_canvas_get_video
	// reads through a dangling canvas->mix.
	//
	const std::string comp = strip_line_comments(
		slurp("streamelements/SEVideoComposition.cpp"));

	//
	// All whitespace removed, not collapsed, and the needles likewise:
	// clang-format decides on its own whether these calls fit on one
	// line, and a reflow must not be able to turn a passing invariant
	// into a failing one.
	//
	std::string flat;
	flat.reserve(comp.size());

	for (std::size_t i = 0; i < comp.size(); ++i) {
		if (!std::isspace(static_cast<unsigned char>(comp[i])))
			flat += comp[i];
	}

	check(flat.find("obs_canvas_get_video(") != std::string::npos,
	      "SEVideoComposition.cpp no longer resolves the video output from "
	      "the canvas -- the ban above would then be vacuous");

	//
	// Named in full, connect AND disconnect. Matching the signal name
	// alone is not enough: the first version of this check passed with
	// the subscription deleted, because the name still appeared in the
	// destructor's disconnect.
	//
	check(flat.find("signal_handler_connect(obs_get_signal_handler(),"
			"\"canvas_video_reset\",handle_canvas_video_reset,"
			"this);") != std::string::npos,
	      "SEVideoComposition.cpp no longer subscribes to "
	      "canvas_video_reset -- without it nothing learns that OBS freed "
	      "this canvas's mix, and reading the canvas becomes a "
	      "use-after-free (CORE-4627)");

	check(flat.find("signal_handler_disconnect(obs_get_signal_handler(),"
			"\"canvas_video_reset\",handle_canvas_video_reset,"
			"this);") != std::string::npos,
	      "SEVideoComposition.cpp no longer unsubscribes from "
	      "canvas_video_reset -- the handler takes `this` raw, so a live "
	      "subscription past the destructor is a use-after-free "
	      "(CORE-4627)");

	check(flat.find("obs_canvas_reset_video(") != std::string::npos,
	      "SEVideoComposition.cpp no longer rebuilds its canvas's video "
	      "mix -- OBS does not rebuild a private canvas's, so outputs on "
	      "the composition can never start after a video reset "
	      "(CORE-4627)");
}

// --- CORE-4619: the three OBS version pins must stay consistent.
//
// libobs refuses a module whose baked LIBOBS_API_VER is GREATER than its own
// -- obs-module.c, logged as "compiled with newer libobs" and returning
// MODULE_INCOMPATIBLE_VER before a line of our code runs -- and accepts one
// built against an older libobs. The check is one-directional and, from our
// side, entirely silent: no crash, no dialog, nothing in our own log.
//
// 26.11.10.1096 shipped that way and was inert on every OBS 32.x install.
// Three constants in two files decide whether that can happen again:
//
//   CHECKOUT              .github/workflows/build.yml, the windows AND the
//                         macos job
//   OBS_REQUIRE_VERSION   CI/obs-streamelements-installer/common.nsh
//   OBS_DOWNLOAD_VERSION  CI/obs-streamelements-installer/common.nsh
//
// Every one of them already carried a comment telling the reader to keep it
// in step with the others. Prose is exactly what failed, which is why this
// reads the numbers.
static std::vector<int> version_parts(const std::string &text)
{
	std::vector<int> parts;
	std::size_t at = 0;

	for (;;) {
		auto dot = text.find('.', at);
		auto piece = text.substr(at, dot == std::string::npos
						     ? std::string::npos
						     : dot - at);

		parts.push_back(piece.empty() ? 0 : std::stoi(piece));

		if (dot == std::string::npos)
			break;

		at = dot + 1;
	}

	return parts;
}

// -1 / 0 / 1, comparing component by component with a missing component read
// as zero, so "32.2" and "32.2.0" are the same version rather than different
// strings.
static int version_compare(const std::string &a, const std::string &b)
{
	auto left = version_parts(a);
	auto right = version_parts(b);

	for (std::size_t i = 0; i < left.size() || i < right.size(); ++i) {
		int l = i < left.size() ? left[i] : 0;
		int r = i < right.size() ? right[i] : 0;

		if (l != r)
			return l < r ? -1 : 1;
	}

	return 0;
}

static std::string version_major_minor(const std::string &v)
{
	auto parts = version_parts(v);

	if (parts.size() < 2)
		return v;

	return std::to_string(parts[0]) + "." + std::to_string(parts[1]);
}

static void check_the_obs_version_pins_stay_consistent()
{
	auto wf = slurp(".github/workflows/build.yml");
	auto nsh = slurp("CI/obs-streamelements-installer/common.nsh");

	//
	// Anchored on a newline followed by whitespace ONLY. That is what keeps
	// the commented-out `# !define OBS_DOWNLOAD_VERSION "27.2.4"` at the top
	// of common.nsh -- five majors below the pin, and the first match in the
	// file -- out of the parse.
	//
	std::regex checkoutRe(
		R"RX(\n[ \t]*CHECKOUT:[ \t]*([0-9]+(?:\.[0-9]+)*)[ \t]*(?:\n|#))RX");

	std::vector<std::string> checkouts;

	for (auto it = std::sregex_iterator(wf.begin(), wf.end(), checkoutRe);
	     it != std::sregex_iterator(); ++it)
		checkouts.push_back((*it)[1].str());

	//
	// Exactly two: one per job. A third would mean a job this check has
	// never reasoned about; one would mean a job stopped pinning and now
	// builds against whatever the runner last checked out.
	//
	check(checkouts.size() == 2,
	      "CORE-4619: build.yml must pin CHECKOUT in exactly two jobs (windows and macos) -- a different count means the OBS pin moved somewhere this check cannot see");

	auto read_define = [&nsh](const char *name) {
		std::regex re(std::string(R"RX(\n[ \t]*!define[ \t]+)RX") +
			      name + R"RX([ \t]+"([0-9]+(?:\.[0-9]+)*)")RX");

		std::vector<std::string> found;

		for (auto it = std::sregex_iterator(nsh.begin(), nsh.end(), re);
		     it != std::sregex_iterator(); ++it)
			found.push_back((*it)[1].str());

		return found;
	};

	auto requires_ = read_define("OBS_REQUIRE_VERSION");
	auto downloads = read_define("OBS_DOWNLOAD_VERSION");

	check(requires_.size() == 1,
	      "CORE-600: common.nsh must define OBS_REQUIRE_VERSION exactly once");
	check(downloads.size() == 1,
	      "CORE-4619: common.nsh must define OBS_DOWNLOAD_VERSION exactly once (the commented-out 27.2.4 line does not count)");

	if (checkouts.size() != 2 || requires_.size() != 1 ||
	    downloads.size() != 1)
		return;

	const std::string &checkout = checkouts[0];
	const std::string &required = requires_[0];
	const std::string &download = downloads[0];

	//
	// 1. The two jobs build one artifact. A split pin ships a Windows DLL
	//    and a macOS one with different compatibility floors, and only one
	//    of them is the floor anybody reasoned about.
	//
	check(checkouts[0] == checkouts[1],
	      (std::string(
		       "CORE-4619: both jobs in build.yml must check out the same OBS tag -- found windows=") +
	       checkouts[0] + " macos=" + checkouts[1])
		      .c_str());

	//
	// 2. The load gate masks the patch byte, so a 32.2.2 build loads on
	//    32.2.0 and 32.2.1 -- and on nothing in 32.1.x. A requirement a
	//    minor below the pin is precisely what lets the installer put the
	//    payload on a host that cannot load it (CORE-600).
	//
	check(version_major_minor(required) == version_major_minor(checkout),
	      (std::string("CORE-600: OBS_REQUIRE_VERSION (") + required +
	       ") must share CHECKOUT's (" + checkout +
	       ") major.minor -- the load gate masks only the patch byte, so a requirement below that minor admits hosts that refuse the module outright")
		      .c_str());

	//
	// 3. The installer offers to install OBS itself. Fetching one older
	//    than the pin installs a host that cannot load the payload the
	//    installer is about to write beside it.
	//
	check(version_compare(download, checkout) >= 0,
	      (std::string("CORE-4619: OBS_DOWNLOAD_VERSION (") + download +
	       ") must never be older than CHECKOUT (" + checkout +
	       ") -- the installer would fetch a host that refuses the module it then installs")
		      .c_str());

	//
	// 4. And the other end of the same download: a requirement above what
	//    we fetch means the installer downloads an OBS its own version
	//    check then rejects.
	//
	check(version_compare(required, download) <= 0,
	      (std::string("CORE-600: OBS_REQUIRE_VERSION (") + required +
	       ") must not be newer than OBS_DOWNLOAD_VERSION (" + download +
	       ") -- the installer would fetch an OBS it then refuses to accept")
		      .c_str());

	//
	// The define is only worth checking if the URL is built from it. A
	// hard-coded version in the URL would let the number above be raised
	// while the installer keeps fetching the old host.
	//
	check(nsh.find(
		      "OBS-Studio-${OBS_DOWNLOAD_VERSION}-Windows-x64-Installer.exe") !=
		      std::string::npos,
	      "CORE-4619: the x64 download URL must interpolate ${OBS_DOWNLOAD_VERSION} -- a literal version there makes the define above decorative");
}

// --- CORE-4674: no output may be started on a video with no frame rate.
//
// obs-nvenc's init_encoder_base() divides by the frame rate of whatever
// video_t the encoder is attached to, with no check of its own:
//
//     keyint = keyint_sec * voi->fps_num / voi->fps_den;
//
// so a composition whose video carries fps_den == 0 kills the process the
// moment the user goes live. SELIVE-1M is 148 machines in 90 days of exactly
// that, as EXCEPTION_INT_DIVIDE_BY_ZERO inside obs-nvenc.dll with
// SEOutputBase::Start() a few frames below it.
//
// CORE-4627 removed one upstream cause. This pins the guard, which is a
// different thing: Start() is the only caller of StartInternal() for all six
// output classes, so the frame rate is checked once, where every output
// passes, whatever zeroed it.
//
// The ordering assertion is the one that matters. A check placed after the
// start would read as diligence and prevent nothing.
static void check_no_output_starts_without_a_usable_frame_rate()
{
	auto body = function_body(
		strip_line_comments(slurp("streamelements/SEOutput.cpp")),
		"bool SEOutputBase::Start()");

	check(!body.empty(),
	      "CORE-4674: SEOutputBase::Start() must exist -- it is the single funnel every output's start passes through");

	if (body.empty())
		return;

	//
	// Flattened, so wrapping the call across four lines -- or clang-format
	// joining it onto one -- cannot defeat the patterns below.
	//
	std::string flat;
	flat.reserve(body.size());

	for (char c : body) {
		if (!std::isspace(static_cast<unsigned char>(c)))
			flat += c;
	}

	const auto video = flat.find("GetVideo()");
	const auto info = flat.find("video_output_get_info(");
	const auto den = flat.find("fps_den");
	const auto refuse = flat.find("returnfalse;", den);
	const auto start = flat.find("StartInternal(");

	check(video != std::string::npos,
	      "CORE-4674: Start() must ask the composition for its video output");
	check(info != std::string::npos,
	      "CORE-4674: Start() must read the video output's info -- the frame rate is not reachable any other way");
	check(den != std::string::npos,
	      "CORE-4674: Start() must test fps_den, the exact value obs-nvenc divides by");

	//
	// Non-vacuity. Without this the ordering check below is satisfied by a
	// Start() that no longer starts anything.
	//
	check(start != std::string::npos,
	      "CORE-4674: Start() must still call StartInternal() -- otherwise this check passes against an output that never starts");

	if (den == std::string::npos || start == std::string::npos)
		return;

	//
	// Reachability, not presence. `if (false && !voi->fps_den)` leaves
	// every pattern above matching and the guard dead, which is how a
	// previous check in this file passed against a branch that could not
	// fire.
	//
	check(refuse != std::string::npos && refuse < start,
	      "CORE-4674: the fps_den test must lead to `return false;` before StartInternal() is reached -- a guard that does not refuse is decoration");

	//
	// And the condition itself has to be able to fire. Every pattern above
	// still matches `if (false && !voi->fps_den)`: the text is there, the
	// `return false;` is there, the order is right, and the guard is dead.
	// So the conjunction is read rather than assumed.
	//
	const auto condBegin = flat.rfind("if(", den);
	const auto condEnd = flat.find("){", den);

	const bool framed = condBegin != std::string::npos &&
			    condEnd != std::string::npos && condBegin < den &&
			    den < condEnd;

	check(framed,
	      "CORE-4674: the fps_den test must sit inside an `if` condition, not in a comment or a log line");

	if (framed) {
		const auto cond = flat.substr(condBegin, condEnd - condBegin);

		check(cond.find("false") == std::string::npos &&
			      cond.find("0&&") == std::string::npos &&
			      cond.find("&&0") == std::string::npos,
		      "CORE-4674: the guard's condition carries a constant-false conjunct, so it can never fire -- every other check here still passes against that");
	}

	check(den < start,
	      "CORE-4674: the frame-rate check must come BEFORE StartInternal() -- after it, libobs has already been handed the zero");

	//
	// The error has to be legible from the page and from the log. A silent
	// false is indistinguishable from "the service rejected us".
	//
	// Both searches start at the fps_den test, and that is not pedantry:
	// the first version searched the whole body, Start() opens with
	// SetError(""), and deleting the guard's own SetError() left the check
	// green. Mutation said so; reading it did not.
	//
	check(flat.find("SetError(", den) < start,
	      "CORE-4674: a refused start must set an error the page can read -- it must be the SetError INSIDE the guard, not the SetError(\"\") that opens Start()");
	check(flat.find("LOG_ERROR", den) < start,
	      "CORE-4674: a refused start must be logged at LOG_ERROR -- this is the only trace when a user reports that Go Live does nothing");
}

// --- CORE-4677: a hotkey has exactly one registrar.
//
// SEHotkeyManager is the only class that registers an OBS hotkey, and
// SENativeObsUIControlsManager is the only one that takes libobs's callback
// routing slot. Neither fact was written down anywhere, and PR #196 is what
// that cost: 385 lines of C++ -- a second registrar, a third persistence
// store, one signal handler per output and a libobs callback registered from
// a constructor -- for a feature a page does in ten lines through
// window.host, and has been able to since API version 1.3 in 2018.
//
// A second registrar is not a style question. Its hotkey is absent from the
// manager's name->id maps, so SerializeHotkeyBindings(.., true) skips it and
// its bindings never reach the startup state -- which is how a feature ends
// up inventing a store of its own -- while setHotkeyBindingTriggers still
// rebinds it by id from a page, so the two disagree about one hotkey. It also
// bypasses the duplicate-name guard that walks obs_enum_hotkeys.
//
// The routing slot is worse than redundant: obs_hotkey_set_callback_routing_func
// has one slot per process, so a second caller silently takes the first one's
// presses.
//
// Presence in the owner is asserted as well as absence everywhere else, for
// the three tokens that appear today. Without that, this check would pass
// against a tree in which nobody registers a hotkey at all.
static void check_only_the_hotkey_manager_registers_hotkeys()
{
	struct rule {
		const char *token;
		const char *owner;
		bool must_appear;
	};

	//
	// The register_* family is listed in full rather than only the one
	// spelling in use, so a hotkey added through a different libobs entry
	// point lands in the same place or fails here.
	//
	static const rule rules[] = {
		{"obs_hotkey_register_frontend", "SEHotkeyManager.cpp", true},
		{"obs_hotkey_pair_register_frontend", "SEHotkeyManager.cpp",
		 false},
		{"obs_hotkey_register_source", "SEHotkeyManager.cpp", false},
		{"obs_hotkey_pair_register_source", "SEHotkeyManager.cpp",
		 false},
		{"obs_hotkey_register_output", "SEHotkeyManager.cpp", false},
		{"obs_hotkey_register_encoder", "SEHotkeyManager.cpp", false},
		{"obs_hotkey_register_service", "SEHotkeyManager.cpp", false},
		{"obs_hotkey_set_callback_routing_func",
		 "SENativeObsUIControlsManager.cpp", true},
		{"obs_hotkey_enable_callback_rerouting",
		 "SENativeObsUIControlsManager.cpp", true},
	};

	constexpr std::size_t kRules = sizeof(rules) / sizeof(rules[0]);

	const char *const dirs[] = {"/streamelements",
				    "/streamelements/SEUtils",
				    "/streamelements/updater",
				    "/streamelements/restore-script-host"};

	std::size_t owner_hits[kRules] = {0};
	int scanned = 0;

	for (const char *const dir : dirs) {
		const std::string path = std::string(se_tests::kRepoRoot) + dir;

		std::error_code ec;
		std::filesystem::directory_iterator it(path, ec);

		check(!ec, (std::string("CORE-4677: cannot read ") + dir +
			    " -- this invariant would then pass vacuously")
				   .c_str());

		for (std::filesystem::directory_iterator end; it != end && !ec;
		     it.increment(ec)) {
			const std::filesystem::path &p = it->path();
			const std::string ext = p.extension().string();

			if (ext != ".cpp" && ext != ".hpp" && ext != ".mm")
				continue;

			std::ifstream in(p.string());

			if (!in)
				continue;

			std::stringstream ss;
			ss << in.rdbuf();

			//
			// Comments stripped first: this file's own rules name
			// every token, and so does the prose in
			// SEHotkeyManager.hpp.
			//
			const std::string stripped =
				strip_line_comments(ss.str());
			const std::string name = p.filename().string();

			//
			// Whitespace removed, and each token matched WITH its
			// opening parenthesis. Both halves are load-bearing: a
			// bare substring search also matches
			// obs_hotkey_register_frontend_RENAMED, so the presence
			// half below passed against a tree in which the owner
			// had renamed its call away. Mutation testing found
			// that; reading the check did not.
			//
			std::string src;
			src.reserve(stripped.size());

			for (std::size_t i = 0; i < stripped.size(); ++i) {
				if (!std::isspace(static_cast<unsigned char>(
					    stripped[i])))
					src += stripped[i];
			}

			++scanned;

			for (std::size_t i = 0; i < kRules; ++i) {
				const std::string needle =
					std::string(rules[i].token) + "(";

				if (src.find(needle) == std::string::npos)
					continue;

				if (name == rules[i].owner) {
					++owner_hits[i];
					continue;
				}

				check(false,
				      (std::string("CORE-4677: ") + name +
				       " calls " + rules[i].token +
				       "() -- only " + rules[i].owner +
				       " may; a page registers a hotkey with addHotkeyBinding() and answers hostHotkeyPressed, so a feature that wants a key needs no C++ at all")
					      .c_str());
			}
		}
	}

	check(scanned > 100,
	      "CORE-4677: scanned too few sources under streamelements/ to be believable -- update this invariant");

	for (std::size_t i = 0; i < kRules; ++i) {
		if (!rules[i].must_appear)
			continue;

		check(owner_hits[i] != 0,
		      (std::string("CORE-4677: ") + rules[i].owner +
		       " no longer calls " + rules[i].token + "()" +
		       " -- if the owner moved, move the rule with it, because this check passes vacuously otherwise")
			      .c_str());
	}
}

// --- CORE-4679: a hotkey registration must not outlive its registrar.
//
// libobs keeps a hotkey registration, and the routing slot, until something
// takes them back. Nothing did. obs_shutdown() stops the hotkey thread at
// obs.c:1422 -- after applicationShutdown() and a QUEUED OBSApp::quit, so
// long after the module teardown that destroys these two managers -- and the
// thread polls every 25 ms under the hotkey lock. This plug-in also asks for
// background presses (obs_hotkey_enable_background_press(true) in SEMain), so
// a key held while OBS closes is dispatched regardless of focus. Both of the
// pointers libobs held were freed by then.
//
// Three paths, two fixes:
//
//   1. ~SEHotkeyManager now unregisters what it registered. ~57 hotkeys on a
//      real profile each held `this` as hotkey->data. This also disarms the
//      third path -- hotkey_routing_func posts
//      QtPostTask(obs_hotkey_trigger_routed_callback(id, pressed)), and that
//      libobs function looks the hotkey up by id, so after unregistration it
//      misses and returns.
//
//   2. ShutdownHotkeys() gives the routing slot back.
//
// The second rule below is the interesting one. libobs dispatches
//
//     if (!reroute_hotkeys) hotkey->func(hotkey->data, ...);
//     else if (router_func) router_func(router_func_data, ...);
//
// so rerouting ON with a null router is the one state in which neither
// branch fires. Disabling rerouting instead is the obvious tidy-up and it
// re-points delivery at every hotkey's own callback -- which is exactly what
// rerouting had been masking. That is why this check bans it rather than
// merely requiring the reset.
static void check_hotkey_registrations_do_not_outlive_their_registrar()
{
	const std::string hk = strip_line_comments(
		slurp("streamelements/SEHotkeyManager.cpp"));

	const std::string dtor =
		function_body(hk, "SEHotkeyManager::~SEHotkeyManager()");

	check(!dtor.empty(),
	      "CORE-4679: ~SEHotkeyManager() not found -- update this invariant");

	const auto unregister = dtor.find("RemoveAllManagedHotkeyBindings");

	check(unregister != std::string::npos,
	      "CORE-4679: ~SEHotkeyManager() must unregister the hotkeys it registered -- libobs keeps each registration, with `this` as its callback data, until obs_shutdown() stops the hotkey thread long after this object is gone");

	const auto disconnect = dtor.find("signal_handler_disconnect");

	check(disconnect != std::string::npos,
	      "CORE-4679: ~SEHotkeyManager() must still disconnect its signal handlers");

	check(disconnect < unregister,
	      "CORE-4679: the signal disconnect must come BEFORE the unregister in ~SEHotkeyManager() -- obs_hotkey_unregister() raises `hotkey_unregister`, which hotkey_change_handler answers with AdviseHostHotkeyBindingsChanged(), i.e. a QtPostTask out of a destructor, once per hotkey, during teardown");

	const std::string ui = strip_line_comments(
		slurp("streamelements/SENativeObsUIControlsManager.cpp"));

	const std::string shutdown = function_body(
		ui, "SENativeObsUIControlsManager::ShutdownHotkeys()");

	check(!shutdown.empty(),
	      "CORE-4679: SENativeObsUIControlsManager::ShutdownHotkeys() not found -- update this invariant");

	//
	// Whitespace removed, so clang-format cannot decide whether this
	// passes by choosing to wrap the call.
	//
	std::string flat;
	flat.reserve(shutdown.size());

	for (std::size_t i = 0; i < shutdown.size(); ++i) {
		if (!std::isspace(static_cast<unsigned char>(shutdown[i])))
			flat += shutdown[i];
	}

	check(flat.find(
		      "obs_hotkey_set_callback_routing_func(nullptr,nullptr)") !=
		      std::string::npos,
	      "CORE-4679: ShutdownHotkeys() must give the routing slot back -- InitHotkeys() hands libobs `this`, and obs->hotkeys.router_func_data stays that freed pointer until obs_shutdown() stops the hotkey thread");

	check(flat.find("obs_hotkey_enable_callback_rerouting(false)") ==
		      std::string::npos,
	      "CORE-4679: ShutdownHotkeys() must NOT disable rerouting -- libobs falls back to hotkey->func(hotkey->data, ...) when rerouting is off, so this would re-point delivery at every still-registered hotkey's own callback. Rerouting ON with a null router is the one state in which neither branch fires");

	//
	// Non-vacuity: the enabling call must still be where it was, or the
	// ban above is banning something nothing was going to do anyway.
	//
	const std::string init = function_body(
		ui, "SENativeObsUIControlsManager::InitHotkeys()");

	check(init.find("obs_hotkey_enable_callback_rerouting(true)") !=
		      std::string::npos,
	      "CORE-4679: InitHotkeys() no longer enables callback rerouting -- if that changed, the reasoning in ShutdownHotkeys() and in this check has to change with it");
}

// CORE-4732 / SELIVE-KN: HTTP workers must be stopped and joined before
// C++ starts destroying the callback state they use. Reverse member
// destruction otherwise destroys the waiting-request map and mutex first.
static void check_message_bus_drains_http_workers_before_member_teardown()
{
	const std::string source =
		strip_line_comments(slurp("streamelements/SEMessageBus.cpp"));
	const std::string dtor =
		function_body(source, "SEMessageBus::~SEMessageBus()");

	check(!dtor.empty(),
	      "CORE-4732: SEMessageBus destructor not found -- update this invariant");
	check(dtor.find("m_listener_http_servers.clear();") !=
		      std::string::npos,
	      "CORE-4732: ~SEMessageBus must clear m_listener_http_servers in its body, stopping and joining HTTP workers before the waiting-request map and mutex are destroyed");

	const std::string header =
		strip_line_comments(slurp("streamelements/SEMessageBus.hpp"));
	check(header.find("m_listener_http_servers") != std::string::npos &&
		      header.find("m_waiting_http_requests") !=
			      std::string::npos,
	      "CORE-4732: the server and waiting-request members must remain for this teardown invariant to be meaningful");
}

// CORE-4733 / SELIVE-4N: CEF close pumps Qt events. A re-entrant dialog
// close must find no browser member, and the outer call must use a tracked
// local in case Qt destroys the browser during that nested loop.
static void check_dialog_browser_teardown_is_reentry_safe()
{
	const std::string header = strip_line_comments(
		slurp("streamelements/SEBrowserDialog.hpp"));

	check(header.find("QPointer<SEBrowserWidget> m_browser") !=
		      std::string::npos,
	      "CORE-4733: SEBrowserDialog::m_browser must be QPointer so Qt parent destruction is tracked");
	check(header.find("SEBrowserWidget* m_browser") == std::string::npos,
	      "CORE-4733: SEBrowserDialog must not keep a raw browser member");

	const std::string body =
		function_body(strip_line_comments(slurp(
				      "streamelements/SEBrowserDialog.cpp")),
			      "SEBrowserDialog::DestroyBrowser");

	check(!body.empty(),
	      "CORE-4733: SEBrowserDialog::DestroyBrowser not found -- update this invariant");
	check(body.find("QPointer<SEBrowserWidget> browser = m_browser;") !=
		      std::string::npos,
	      "CORE-4733: DestroyBrowser must take a tracked local browser handle");

	const auto clear = body.find("m_browser = nullptr;");
	const auto close = body.find("browser->DestroyBrowser();");
	check(clear != std::string::npos && close != std::string::npos &&
		      clear < close,
	      "CORE-4733: m_browser must be cleared before CEF teardown can re-enter dialog close");

	const auto check_after_close = body.find("if (!browser)", close);
	const auto deferred_delete =
		body.find("browser->deleteLater();", close);
	check(close != std::string::npos &&
		      check_after_close != std::string::npos &&
		      deferred_delete != std::string::npos &&
		      check_after_close < deferred_delete,
	      "CORE-4733: the tracked local must be checked after CEF teardown before deleteLater()");
	check(body.find("delete browser.data();") != std::string::npos,
	      "CORE-4733: owner teardown must retain exactly one immediate deletion path");
	check(body.find("m_browser->deleteLater") == std::string::npos &&
		      body.find("delete m_browser") == std::string::npos,
	      "CORE-4733: browser deletion must go through the checked local handle, never m_browser");
}

// SELIVE-2WP: OBS can destroy the broadcast button before its filter.
static void check_visibility_tracker_detaches_only_from_a_live_target()
{
	const auto header = strip_line_comments(
		slurp("streamelements/SENativeObsUIControlsManager.hpp"));
	const auto tracker =
		function_body(header, "class WidgetVisibilityChangeTracker");
	const auto destructor =
		function_body(tracker, "~WidgetVisibilityChangeTracker()");

	const std::regex guardedTarget(R"(QPointer<QObject>\s+m_target;)");
	const std::regex liveTargetRemoval(
		R"(\{\s*if\s*\(m_target\)\s*\{\s*)"
		R"(m_target->removeEventFilter\(this\);\s*\}\s*\})");
	check(std::regex_search(tracker, guardedTarget),
	      "SELIVE-2WP: the visibility tracker must use a guarded target");
	check(std::regex_match(destructor, liveTargetRemoval),
	      "SELIVE-2WP: remove the event filter only if the target is live");
}

// SELIVE-2R5: Qt failed while delivering posted events from inside the
// dock reorder. Returning to Qt avoids dispatching them under the lock.
static void check_dock_reorder_does_not_drain_events()
{
	const auto source = strip_line_comments(
		slurp("streamelements/SEBrowserWidgetManager.cpp"));
	const auto body = function_body(
		source,
		"SEBrowserWidgetManager::InsertDockingWidgetRelativeToId(");

	check(body.find("->removeDockWidget(") != std::string::npos &&
		      body.find("->addDockWidget(") != std::string::npos &&
		      body.find("->tabifyDockWidget(") != std::string::npos,
	      "SELIVE-2R5: dock reorder no longer has the expected layout "
	      "operations; revisit the event-drain invariant");

	const std::regex pump(
		R"(\b(?:SEDrainEventQueue|sendPostedEvents|processEvents)\s*\()");
	check(!std::regex_search(body, pump),
	      "SELIVE-2R5: dock reorder must leave queued events for Qt's event "
	      "loop instead of draining them under the manager lock");
}

static void check_windows_startup_docks_do_not_activate()
{
	const auto source = strip_line_comments(
		slurp("streamelements/SEWidgetManager.cpp"));
	const auto addDock =
		function_body(source, "bool SEWidgetManager::AddDockWidget(");
	const auto gate = addDock.find(
		"const bool activateDock = SEIsEventPumpAllowed();");
	const auto show = addDock.find("dock->setWidget(widget);");
	const auto noActivation = addDock.find("Qt::WA_ShowWithoutActivating");
	const auto activate = addDock.find("dock->activateWindow();");
	const auto activeBranch = function_body(addDock, "if (activateDock)");
	const std::regex passiveShow(
		R"(if\s*\(!activateDock\)\s*dock->setAttribute\(Qt::WA_ShowWithoutActivating\);)");
	check(gate < noActivation && noActivation < show && show < activate &&
		      activate != std::string::npos &&
		      std::regex_search(addDock, passiveShow) &&
		      activeBranch.find("dock->activateWindow();") !=
			      std::string::npos,
	      "Windows startup docks must show without activating; keep "
	      "explicit activation for docks opened at runtime");

	const auto browser = strip_line_comments(
		slurp("streamelements/SEBrowserWidget.cpp"));
	const auto filter =
		function_body(browser, "bool SEBrowserWidget::eventFilter(");
	const std::regex passiveFocus(
		R"(if\s*\(event->type\(\)\s*==\s*QEvent::FocusIn\s*&&\s*)"
		R"(watched->inherits\("QWindowContainer"\)\s*&&\s*)"
		R"(static_cast<QFocusEvent \*>\(event\)->reason\(\)\s*==\s*)"
		R"(Qt::ActiveWindowFocusReason\)\s*\{\s*return true;)");
	check(browser.find("m_cefWidget->installEventFilter(this);") !=
			      std::string::npos &&
		      filter.find("QEvent::ChildPolished") <
			      filter.find("child->installEventFilter(this);") &&
		      std::regex_search(filter, passiveFocus) &&
		      filter.find(
			      "return QWidget::eventFilter(watched, event);") !=
			      std::string::npos,
	      "Windows browser containers must ignore passive activation "
	      "without suppressing other focus events");
	const auto focusIn =
		function_body(browser, "void SEBrowserWidget::focusInEvent(");
	const std::regex passiveForward(
		R"(if\s*\(event->reason\(\)\s*==\s*Qt::ActiveWindowFocusReason\)\s*return;)");
	std::smatch forwardGuard;
	check(std::regex_search(focusIn, forwardGuard, passiveForward) &&
		      static_cast<size_t>(forwardGuard.position()) <
			      focusIn.find("m_cefWidget->setFocus();") &&
		      focusIn.find("m_cefWidget->setFocus();") !=
			      std::string::npos,
	      "Windows must not forward passive activation as explicit "
	      "focus to the browser");
}

static void check_selive_initializes_once_across_windows_layouts()
{
	const auto module = slurp("obs-streamelements-core-plugin.cpp");
	const auto claim = module.find("if (!ClaimModuleForProcess())");
	const auto source =
		module.find("obs_register_source(&audio_wrapper_source)");
	const auto post =
		module.find("s_registeredFrontendCallback.exchange(true)");
	const auto callback = module.find(
		"obs_frontend_add_event_callback(handle_obs_frontend_event");
	const auto start =
		module.find("s_startedInitialization.exchange(true)");
	const auto root = module.find("s_main = SEMain::Create()");
	check(module.find("CreateMutexW(nullptr, FALSE, name.c_str())") !=
			      std::string::npos &&
		      module.find("std::to_wstring(GetCurrentProcessId())") !=
			      std::string::npos &&
		      module.find("error == ERROR_ALREADY_EXISTS") !=
			      std::string::npos &&
		      claim < source && source != std::string::npos,
	      "CORE-2972: a second DLL must not register sources in this OBS process");
	check(post < callback && callback != std::string::npos &&
		      start < root && root != std::string::npos,
	      "CORE-2972: register the frontend callback once and build only one root");

	const auto paths = slurp("CI/selive-windows-layout.nsh");
	const auto installer =
		slurp("CI/obs-streamelements-installer/main.nsi");
	const auto uninstaller =
		slurp("CI/obs-streamelements-uninstaller/main.nsi");
	check(paths.find(R"("$APPDATA\obs-studio\plugins")") !=
			      std::string::npos &&
		      paths.find(R"("$INSTDIR\plugins")") !=
			      std::string::npos &&
		      paths.find(R"("$g_pluginDir\bin\64bit")") !=
			      std::string::npos &&
		      paths.find(R"("$INSTDIR\obs-plugins\64bit")") !=
			      std::string::npos &&
		      installer.find(R"(ExtractSEModule "$g_pluginStage")") !=
			      std::string::npos &&
		      installer.find(
			      R"(ExtractSEModule "$g_pluginStage\bin\64bit")") !=
			      std::string::npos &&
		      installer.find(R"(ExtractSEModule "$g_legacyBin")") !=
			      std::string::npos &&
		      installer.find(
			      R"(SEMoveFile "$INSTDIR\obs-plugins\64bit\${SE_MODULE}.dll" "$g_legacyModuleBackup")") !=
			      std::string::npos &&
		      uninstaller.find(R"(RMDir /r "$g_pluginDir")") !=
			      std::string::npos,
	      "CORE-2972: both layouts must be installed and removed; do not leave a second OBS 32-visible copy");
	const auto diagnostics =
		slurp("CI/obs-streamelements-installer/diagnostics.nsh");
	const auto helper = slurp("CI/installer-payload/main.cpp");
	const auto helperAction =
		slurp(".github/actions/installer-payload/action.yml");
	check(installer.find("SE_SAFE_LAYOUT_TEST") == std::string::npos &&
		      uninstaller.find("SE_SAFE_LAYOUT_TEST") ==
			      std::string::npos &&
		      installer.find("Call InstallStandardSELivePayload") !=
			      std::string::npos &&
		      helper.find("NtCreateFile") != std::string::npos &&
		      helper.find("NtSetInformationFile") !=
			      std::string::npos &&
		      helperAction.find("Test-Payload.ps1") !=
			      std::string::npos &&
		      helperAction.find("TimeStamperCertificate") !=
			      std::string::npos,
	      "CORE-2972: the product installer must use the tested native helper, signed before packaging");
	check(diagnostics.find("kernel32::MoveFileW") != std::string::npos &&
		      diagnostics.find("i .r7 ?e'\n    Pop $g_payloadError") !=
			      std::string::npos &&
		      diagnostics.find(
			      "Call LogPayloadFailure\n        Goto") !=
			      std::string::npos,
	      "CORE-2972: capture the rename error before logging or rolling back");

	const auto updater = slurp("streamelements/updater/updater.cpp");
	check(updater.find("QCoreApplication::applicationFilePath()") !=
			      std::string::npos &&
		      updater.find("obs_get_module_binary_path") ==
			      std::string::npos &&
		      updater.find(R"(arguments += " /PORTABLE")") !=
			      std::string::npos &&
		      updater.find("setNativeArguments(") != std::string::npos,
	      "CORE-2972: pass the actual OBS target and portable mode through /D= without tokenizing a path with spaces");

	check(updater.find("windows_dual_plugin_layout") == std::string::npos &&
		      updater.find("StreamElements.Updater.LegacyDowngrade") ==
			      std::string::npos,
	      "CORE-2972: do not override the normal downgrade policy based "
	      "on the target installer layout");
}

static void check_optional_assets_use_utf8_and_the_ui_thread()
{
	const auto importer = strip_line_comments(slurp(
		"streamelements/SEExternalSceneDataProviderSlobsClient.cpp"));
	const auto constructor = function_body(
		importer,
		"SEExternalSceneDataProviderSlobsClient::SEExternalSceneDataProviderSlobsClient(");
	check(constructor.find("os_get_config_path_ptr(") !=
			      std::string::npos &&
		      constructor.find("std::filesystem::u8path(path)") !=
			      std::string::npos &&
		      constructor.find(
			      "std::filesystem::is_directory(directory, ec)") !=
			      std::string::npos &&
		      constructor.find("catch (const std::system_error") !=
			      std::string::npos,
	      "SELIVE-2TA: an unavailable Streamlabs directory must not throw during startup");

	const auto icons = strip_line_comments(
		slurp("streamelements/SERemoteIconLoader.cpp"));
	const auto http = icons.find("m_task = HttpGetAsync(");
	const auto copy = icons.find("QByteArray bytes(", http);
	const auto post = icons.find("QtPostTask(ForRequest(", copy);
	const auto pixmap = icons.find("QPixmap pixmap;", http);
	check(http < copy && copy < post && post < pixmap &&
		      pixmap != std::string::npos &&
		      icons.find("QByteArray::fromRawData") ==
			      std::string::npos &&
		      icons.find("state->m_generation == generation") !=
			      std::string::npos,
	      "SELIVE-2TW: own the response bytes and decode only on the current Qt request");
}

static void check_svg_shader_is_checked_before_source_creation()
{
	const auto catalog = strip_line_comments(
		slurp("streamelements/SEUtils/SEObsSourceCatalogUtils.cpp"));
	const auto guard =
		function_body(catalog, "CheckSourceCreationAvailability(");
	check(guard.find("std::strcmp(id, \"svg_source\")") !=
			      std::string::npos &&
		      guard.find(
			      "obs_get_module_data_path(obs_get_module(\"svg-source\"))") !=
			      std::string::npos &&
		      guard.find("\"/shaders/svg.effect\"") !=
			      std::string::npos &&
		      guard.find("os_quick_read_utf8_file(") !=
			      std::string::npos &&
		      guard.find("if (shader && *shader)") != std::string::npos,
	      "SELIVE-298: check the SVG shader at the loaded module's data path");

	const auto list = function_body(
		catalog, "static void SerializeAvailableSourceTypes(");
	const auto verify = list.find("CheckSourceCreationAvailability(");
	const auto missing = list.find("SvgDataDirectoryMissing");
	const auto fallback = list.find("SerializeSvgSourceMetadata(");
	const auto cache = list.find("cache.count(");
	const auto create = list.find("obs_source_create_private(");
	check(verify < missing && missing < fallback && fallback < cache &&
		      cache < create && create != std::string::npos,
	      "SELIVE-298: keep instance enumeration, but use uncached metadata only when SVG data is missing");
	const auto directory = function_body(
		catalog, "static bool SvgDataDirectoryIsMissing(");
	check(directory.find("std::filesystem::file_type::not_found") !=
			      std::string::npos &&
		      directory.find("std::errc::no_such_file_or_directory") !=
			      std::string::npos,
	      "SELIVE-298: distinguish a missing SVG data directory from other file errors");
	const auto metadata =
		function_body(catalog, "SerializeSvgSourceMetadata(");
	check(metadata.find("obs_get_source_defaults(") != std::string::npos &&
		      metadata.find("obs_source_create") == std::string::npos &&
		      metadata.find("obs_source_properties") ==
			      std::string::npos,
	      "SELIVE-298: listing metadata must not create an SVG instance or fetch its properties");
	const auto canCreate =
		function_body(catalog, "bool CanCreateObsSourceType(");
	check(std::regex_search(
		      canCreate,
		      std::regex(R"(==\s*SourceCreationAvailability::Ready)")),
	      "SELIVE-298: the catalog fallback must not enable ordinary SVG creation");

	const auto props =
		function_body(catalog, "void SerializeObsSourceProperties(");
	check(props.find("CanCreateObsSourceType(") <
			      props.find("obs_source_create_private(") &&
		      props.find("obs_source_create_private(") !=
			      std::string::npos,
	      "SELIVE-298: check the shader before explicitly querying SVG properties");
}

int main()
{
	check_c2_video_encoder_template_match();
	check_c4_no_self_assign_cefclientid();
	check_c5_cefparsejson_null_guarded();
	check_cefparsejson_results_are_guarded_everywhere();
	check_c6_audio_encoder_bounds();
	check_c10_no_duplicate_handler_setcurrentprofile();
	check_menu_manager_update_guarded();
	check_widget_manager_dtor_does_not_drain_events();
	check_widget_maps_hold_qpointer();
	check_event_pumps_are_counted();
	check_dock_deletion_is_gated();
	check_obs_close_is_watched();
	check_both_sentry_doors_are_owned();
	check_abort_path_drops_own_frames();
	check_the_abort_door_does_not_report_a_reentry();
	check_queued_window_tasks_do_not_capture_a_raw_this();
	check_sentry_is_handed_the_fault_not_our_handler();
	check_sentry_init_is_diagnosable();
	check_queued_tasks_suppressed_during_crash();
	check_oom_handler_observes_and_chains();
	check_guard_buffer_released_first();
	check_consent_prompt_is_bounded();
	check_encoder_released_once_per_object();
	check_scene_signal_handler_lifetime();
	check_sentry_wer_is_not_beside_the_host_executable();
	check_wer_module_gates_before_forwarding();
	check_prompt_discloses_automatic_reports();
	check_wer_registration_prefix_is_asserted();
	check_every_emitted_output_is_declared();
	check_full_release_adopts_before_cancelling();
	check_wer_skip_is_conditional_on_the_handler_flag();
	check_wer_gate_judges_below_the_handler_frame();
	check_consent_prompt_does_not_pump_foreign_messages();
	check_no_dock_is_added_to_an_invalid_area();
	check_widget_teardown_leaves_the_paint_tree();
	check_no_config_handle_escapes_an_early_return();
	check_wyvrn_signature_check_is_not_disabled();
	check_wyvrn_sdk_calls_stay_on_the_sdk_thread();
	check_wyvrn_init_reports_its_outcome_to_analytics();
	check_the_analytics_managers_shared_state_is_atomic();
	check_config_never_hands_libobs_a_null_config();
	check_config_operations_are_serialized_with_close();
	check_rejected_signature_stops_the_handler();
	check_injected_services_are_not_also_fetched_globally();
	check_api_handler_takes_its_services_by_injection();
	check_api_handler_locks_the_services_once_per_dispatch();
	check_nothing_but_the_manager_owns_the_services_container();
	check_the_invoke_handler_is_not_immortal();
	check_the_config_is_owned_and_closed_explicitly();
	check_only_the_destructor_starts_teardown();
	check_the_config_is_closed_before_the_queue_is_drained();
	check_the_root_is_not_a_singleton();
	check_no_singletons_remain();
	check_non_modal_dialogs_are_closed_by_their_owner();
	check_state_persistence_borrows_the_managers_it_serializes();
	check_widget_manager_does_not_own_state_persistence();
	check_api_services_container_is_not_emptied_at_teardown();
	check_api_services_is_a_container_and_nothing_else();
	check_crash_path_filesystem_calls_never_throw();
	check_every_published_service_is_watched_at_teardown();
	check_signal_handler_data_holds_the_composition_per_path();
	check_data_driven_scans_do_not_call_os_file_exists();
	check_the_scene_manager_drains_outside_its_mutex();
	check_signal_handler_data_holds_its_owners_weakly();
	check_the_scene_manager_is_attached_where_it_is_built();
	check_the_services_are_released_at_the_end_of_shutdown();
	check_deferred_deletes_hold_services_weakly();
	check_api_handler_obs_qt_tokens_only_go_down();
	check_the_api_call_lock_stays_per_translation_unit();
	check_the_trace_log_level_memo_is_computed_once();
	check_handler_include_closure_only_goes_down();
	check_handler_bodies_type_check_before_they_read();
	check_services_type_check_what_the_handlers_hand_them();
	check_every_stand_in_can_answer_the_handler_that_calls_it();
	check_every_source_file_ends_with_a_newline();
	check_no_platform_guard_uses_the_bare_APPLE_macro();
	check_no_shared_mutex_is_acquired_recursively();
	check_no_transition_call_runs_under_the_current_scene_lock();
	check_counted_references_are_given_back_to_the_counter();
	check_contract_default_arguments_agree_with_their_overrides();
	check_the_dispatch_gate_opens_before_the_first_browser_widget();
	check_the_windows_module_is_packaged_where_the_installer_reads_it();
	check_selive_initializes_once_across_windows_layouts();
	check_svg_shader_is_checked_before_source_creation();
	check_the_diagram_stylesheets_stay_identical();
	check_no_video_output_handle_is_cached();
	check_the_obs_version_pins_stay_consistent();
	check_no_output_starts_without_a_usable_frame_rate();
	check_optional_assets_use_utf8_and_the_ui_thread();
	check_only_the_hotkey_manager_registers_hotkeys();
	check_hotkey_registrations_do_not_outlive_their_registrar();
	check_message_bus_drains_http_workers_before_member_teardown();
	check_dialog_browser_teardown_is_reentry_safe();
	check_dock_reorder_does_not_drain_events();
	check_windows_startup_docks_do_not_activate();
	check_visibility_tracker_detaches_only_from_a_live_target();

	if (failures) {
		std::fprintf(stderr, "%d source invariant(s) violated\n",
			     failures);
		return 1;
	}
	std::puts("test_source_invariants: all invariants hold");
	return 0;
}
