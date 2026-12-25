- Fix: Windows setup could refuse an existing OBS plug-in folder and
  incorrectly ask users to close OBS. Setup now supports the existing shared
  folder owner and logs the failed operation when installation cannot finish.
- Fix: standard Windows installs now use the legacy OBS installation folder
  for OBS 32.2.x and the modern ProgramData location for OBS 33 and newer.
  Portable installs continue to support both layouts.
- New: Windows setup saves detailed local logs with the failed operation,
  affected path, Windows error, and rollback results. The installer shows
  where to find the logs so they can be shared with support.
- Fix: upgrading to the modern Windows layout no longer fails solely because
  the old SE.Live DLL is writable by ordinary users.
- Fix: migrating to the modern Windows layout leaves the old SE.Live data
  folder untouched, so its permissions no longer block the upgrade.
- Fix: writable or locked legacy debug symbols and helper files no longer
  block migration to the modern Windows layout.
