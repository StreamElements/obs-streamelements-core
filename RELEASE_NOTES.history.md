### 27.1.1.1206

- New: the Windows installer now uses the modern OBS plug-in location ahead of OBS Studio 34 while keeping standard and portable OBS 32.2.x and 33.0.x installations working. Install this update to ensure support for OBS 34 and newer.
- New: if Windows setup fails, it shows where to find local logs with the failed step, affected path, Windows error when available, and rollback results.
- Fix: include the module version so OBS Studio 33.1 recognizes and loads SE.Live.
- Fix: Windows upgrades target the running OBS installation, preserve portable mode, and prevent old and new copies of SE.Live from adding duplicate menus or docks.
- Fix: Windows setup and uninstall could crash while checking for files in a plug-in folder that did not exist.
- Fix: importing from Streamlabs Desktop could fail or crash when its settings path was long, contained non-ASCII characters, or was unavailable.
- Fix: loading a local asset larger than 4 GiB could fail, and a partial read could return the wrong data.
- Fix: OBS could crash when a remote icon finished loading after the control that requested it was replaced or closed.
- Fix: opening the source catalog no longer crashes OBS when the SVG Source plug-in is missing its data files or shader.
- Fix: OBS could crash on exit if its broadcast button was destroyed before SE.Live finished cleaning up.
- Fix: reading SE.Live settings while OBS was closing could crash the application.
- Fix: resetting SE.Live onboarding could crash OBS while removing a dock's video preview.
- Fix: the SE.Live crash reporter on Windows no longer loads debug symbols inside the failing OBS process when deciding whether to report a crash.
- Fix: reordering SE.Live docks now finishes before OBS processes the pending window updates.
- Fix: OBS could freeze on Windows at startup when restored SE.Live browser docks fought for focus.
- Fix: standard Windows installs use the selected OBS installation folder for OBS 32.2.x and the modern ProgramData location for OBS 33 and newer. Portable installs keep their existing layouts.
- Fix: Windows setup now works with existing shared OBS plug-in folders and no longer incorrectly asks you to close OBS when a folder permission check fails.
- Fix: upgrading to the modern Windows layout retires old SE.Live modules without requiring permission changes to old debug files, helpers, or data folders.

### 26.11.25.1141

- New: added support for Razer WYVRN Chroma and Haptics integration
- Fix: switching profiles through the host API failed for any profile whose name OBS changed to make a directory, such as "TWITCH Warlock" (the id `getAllProfiles` returns was rejected by `setCurrentProfile`)
- Fix: OBS Studio could crash during shutdown while a page-created local HTTP server still had an unanswered request
- Fix: OBS Studio could crash when a SE.Live dialog was closed while its browser was still shutting down
- Fix: crash reports could be sent for crashes in OBS or Qt that SE.Live had no part in, when OBS crashed a second time inside its own crash dialog
- Fix: if a SE.Live canvas ever loses its video, starting a stream or recording on it now fails with a message instead of closing OBS Studio
- Fix: saving a Backtrack clip no longer leaves the output's resources behind, which repeated saves used to accumulate and a clean shutdown then reported as a leak
- Fix: a hotkey pressed while OBS Studio is shutting down could crash it on the way out
- Fix: OBS Studio could crash when starting a stream or recording from a SE.Live canvas, after OBS Studio’s video settings had been changed earlier in the same session
- Fix: a single crash could be reported twice, and the second report was uploaded without asking for consent
- Fix: OBS Studio could crash while a SE.Live “please wait” window was being closed, typically as OBS Studio shut down
- Fix: crash reports are now grouped and named by the code that actually failed, instead of by the crash reporter itself
- Fix: OBS Studio could crash while SE.Live docking panels were being removed, or as the plug-in shut down
- Fix: SE.Live could stop OBS Studio from starting when its own settings file could not be opened, for example on a read-only or unreachable settings folder; it now starts with default settings instead
- Fix: closing a SE.Live panel could crash OBS Studio if the panel was redrawn while it was closing
- Fix: the crash reporter could itself crash while preparing a report, for users whose Windows user name contains accented or non-Latin characters, or when files in the OBS Studio settings folder changed at that moment
- Fix: OBS Studio could hang on exit, with the window gone but the process still running, when closed shortly after start-up while an update prompt was on screen
- Fix: crash when exiting OBS Studio while a SE.Live dock was still starting up
- Fix: SE.Live crashed on every start-up if its saved layout had been corrupted; the layout is now reset instead
- Fix: OBS Studio could crash after a scene item group added through SE.Live was removed or ungrouped, the next time an item in that scene was selected, moved, renamed or changed
- Fix: OBS Studio could freeze completely when a scene was changed on a SE.Live canvas using a stinger transition — the window kept drawing but nothing responded, and the process had to be ended by hand
- Fix: OBS Studio could freeze when a SE.Live canvas was looked up while another canvas was being added or removed
- Fix: SE.Live could close OBS Studio instantly, without a crash report, when one of its pages sent an unexpected value to any of twenty-one plug-in functions
- Fix: SE.Live panels could stop responding for the rest of the session after a single web request that never completed
- Fix: a SE.Live dock could start up with no connection to OBS Studio, and stay unusable until it was reloaded
- Fix: a SE.Live dialog requested without a description never answered, leaving the page waiting indefinitely
- Fix: crashes when a scene or scene item changed while the canvas that owned it was being destroyed
- Fix: OBS Studio could be left with scene collection autosave turned off, and a SE.Live progress window on screen, if a SE.Live operation was still open when OBS Studio closed
- Fix: SE.Live's local file server checked request signatures against a key it had never initialised, so a signature it had not issued could be accepted
- Fix: SE.Live ignored the system proxy bypass list, sending even requests to the local machine through a configured proxy
- Fix: SE.Live leaked an internal listener, and any local web server its page had started, for every pop-up window and background panel opened; events could also be sent to panels that had already closed
- Fix: small memory leak each time SE.Live scanned the settings folder for referenced files
- Fix: saving a replay buffer clip from a SE.Live canvas leaked two internal references each time
- Fix: adding a hotkey binding through the JavaScript API reported success when the binding had been rejected
- Fix: on macOS, SE.Live's "open file location" did nothing instead of revealing the file in Finder
- Infra: new code signing certificate on Windows

### 26.9.4.994

- Fix: lazy video encoder creation on use to reduce GPU resource consumption
- Fix: cache encoder basic properties to reduce GPU resource consumption
- Fix: crash under certain conditions when scenes are changed
- Fix: use OBS private canvas objects in custom video compositions instead of OBS views directly
- Fix: adjust unknown encoder video formats to preferred NV12 video format
- Fix: crashes triggered by corrupted memory
- Fix: crashes triggered by OBS Studio update
- Fix: crashes triggered by exiting OBS Studio
- Fix: crash triggered by a race between the OBS Update dialog on start-up and SE.Live
- Fix: crash when stopping a stream while broadcasting from more than one canvas or to more than one destination
- Fix: crashes caused by running out of memory were not reported
- Fix: crash reporting silently unavailable on installations with a long configuration path
- Fix: some crashes were reported without asking permission first, and without the details needed to act on them
- Fix: crashes caused by memory corruption or a fatal internal check were not reported at all
- Fix: OBS Studio could be left running and unresponsive after a crash when the report prompt was blocked behind another window
- Fix: SE.Live docks were registered incorrectly with the OBS window, corrupting the saved layout
- Fix: the crash report prompt no longer processes unrelated window messages while a crash is being collected
- Fix: crash when switching scene collections, caused by SE.Live docks not being registered correctly with the OBS window
- Fix: OBS Studio could crash a second time while the crash report prompt was on screen, losing the report being collected
- Fix: crashes originating in other plug-ins could be reported as SE.Live crashes
- Fix: small memory leak during the update check
- Fix: crash when a scene item changed while its video composition was being destroyed
- Fix: scene item data returned to the JavaScript API was missing its videoCompositionId
- Fix: a local file request with a bad signature was correctly refused, but leaked a file handle each time
- Infra: removed the unused 32-bit installer build
- Infra: crash reporting backend switched to sentry.io
- Breaking change: SE.Live now requires at least OBS 32.2.0

