#include <windows.h>
#include <aclapi.h>
#include <objbase.h>
#include <sddl.h>
#include <shlobj.h>
#include <winternl.h>

#include <array>
#include <cwctype>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {
HANDLE logFile = nullptr;

void log_line(const std::wstring &text)
{
	SYSTEMTIME now{};
	GetSystemTime(&now);
	wchar_t stamp[48]{};
	swprintf_s(stamp, L"%04u-%02u-%02uT%02u:%02u:%02u.%03uZ ", now.wYear,
		   now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
		   now.wMilliseconds);
	const std::wstring line = stamp + text + L"\r\n";
	std::wcout << line;
	if (logFile) {
		DWORD written = 0;
		const auto bytes =
			static_cast<DWORD>(line.size() * sizeof(wchar_t));
		if (!WriteFile(logFile, line.data(), bytes, &written,
			       nullptr) ||
		    written != bytes) {
			std::wcout
				<< L"WARNING: Writing payload.log failed; use setup Details.\n";
			logFile = nullptr;
		}
	}
}
constexpr wchar_t module[] = L"obs-streamelements-core";
constexpr wchar_t library[] = L"obs-streamelements-core.dll";
constexpr const wchar_t *legacyModuleAliases[] = {
	L"obs-streamelements.dll", L"obs-streamelements_qt5.dll",
	L"obs-streamelements-core_qt5.dll", L"obs-streamelements_qt6.dll",
	L"obs-streamelements-core_qt6.dll"};
constexpr DWORD sharePinned = FILE_SHARE_READ | FILE_SHARE_WRITE;
constexpr DWORD dirRead = FILE_LIST_DIRECTORY | FILE_TRAVERSE |
			  FILE_READ_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE;
constexpr DWORD fileRead = FILE_READ_DATA | FILE_READ_ATTRIBUTES |
			   READ_CONTROL | SYNCHRONIZE;
constexpr DWORD dirEdit = dirRead | DELETE;
constexpr DWORD fileEdit = fileRead | DELETE;

struct Failure {
	std::wstring operation;
	DWORD code;
};

[[noreturn]] void fail(const std::wstring &operation,
		       DWORD code = GetLastError())
{
	throw Failure{operation, code};
}

void report(const Failure &error)
{
	wchar_t message[256]{};
	FormatMessageW(
		FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
		nullptr, error.code, 0, message, _countof(message), nullptr);
	std::wstring text(message);
	while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n'))
		text.pop_back();
	log_line(L"ERROR " + error.operation + L": Win32 " +
		 std::to_wstring(error.code) + L" " + text);
}

class Handle {
public:
	Handle() = default;
	explicit Handle(HANDLE value) : value(value) {}
	Handle(const Handle &) = delete;
	Handle &operator=(const Handle &) = delete;
	Handle(Handle &&other) noexcept
		: value(std::exchange(other.value, nullptr))
	{
	}
	Handle &operator=(Handle &&other) noexcept
	{
		Handle old(std::exchange(value,
					 std::exchange(other.value, nullptr)));
		return *this;
	}
	~Handle()
	{
		if (value && value != INVALID_HANDLE_VALUE)
			CloseHandle(value);
	}
	explicit operator bool() const
	{
		return value && value != INVALID_HANDLE_VALUE;
	}
	operator HANDLE() const { return value; }

private:
	HANDLE value = nullptr;
};

struct LocalDeleter {
	void operator()(void *value) const { LocalFree(value); }
};
using LocalPtr = std::unique_ptr<void, LocalDeleter>;

std::wstring display_path(HANDLE handle)
{
	const DWORD savedError = GetLastError();
	std::wstring path(32768, L'\0');
	const DWORD count = GetFinalPathNameByHandleW(
		handle, path.data(), static_cast<DWORD>(path.size()), 0);
	SetLastError(savedError);
	if (!count || count >= path.size())
		return L"<path unavailable>";
	path.resize(count);
	return path;
}

std::wstring sid_text(PSID sid)
{
	LPWSTR str = nullptr;
	if (!sid || !ConvertSidToStringSidW(sid, &str))
		return L"<owner unavailable>";
	LocalPtr memory(str);
	return str;
}

template<class T> T proc(const char *name)
{
#pragma warning( \
	suppress : 4191) // ntdll entry points use the NTAPI calling convention.
	const auto result = reinterpret_cast<T>(
		GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name));
	if (!result)
		fail(L"Load Windows directory API");
	return result;
}

struct Native {
	using Create = NTSTATUS(NTAPI *)(PHANDLE, ACCESS_MASK,
					 POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
					 PLARGE_INTEGER, ULONG, ULONG, ULONG,
					 ULONG, PVOID, ULONG);
	using Set = NTSTATUS(NTAPI *)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG,
				      FILE_INFORMATION_CLASS);
	using ToWin32 = ULONG(NTAPI *)(NTSTATUS);
	Create create = proc<Create>("NtCreateFile");
	Set set = proc<Set>("NtSetInformationFile");
	ToWin32 win32 = proc<ToWin32>("RtlNtStatusToDosError");
};

Native &native()
{
	static Native value;
	return value;
}

void check_name(const std::wstring &name)
{
	if (name.empty() || name.size() > 255 || name == L"." ||
	    name == L".." || name.back() == L'.' || name.back() == L' ' ||
	    name.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos)
		fail(L"Invalid directory entry name", ERROR_INVALID_NAME);
}

DWORD attributes(HANDLE handle, const std::wstring &name)
{
	FILE_ATTRIBUTE_TAG_INFO info{};
	if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &info,
					  sizeof(info)))
		fail(L"Read attributes of " + name);
	if (info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
		fail(L"Refusing a redirected entry: " + name,
		     ERROR_REPARSE_POINT_ENCOUNTERED);
	return info.FileAttributes;
}

LocalPtr descriptor(bool directory)
{
	PSECURITY_DESCRIPTOR sd = nullptr;
	const auto sddl =
		directory
			? L"O:BAG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FRFX;;;BU)"
			: L"O:BAG:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FRFX;;;BU)";
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
		    sddl, SDDL_REVISION_1, &sd, nullptr))
		fail(L"Prepare SE.Live directory permissions");
	return LocalPtr(sd);
}

enum class OpenMode : ULONG { existing = 1, fresh = 2, ensure = 3 };

Handle open(HANDLE parent, const std::wstring &name, DWORD access, bool dir,
	    OpenMode mode = OpenMode::existing, bool optional = false)
{
	check_name(name);
	const auto length = static_cast<USHORT>(name.size() * sizeof(wchar_t));
	UNICODE_STRING path{length, length, const_cast<wchar_t *>(name.data())};
	// A single component, relative to a pinned handle. Never honor reparses.
	constexpr ULONG objDontReparse = 0x1000;
	auto sd = mode == OpenMode::existing ? LocalPtr{} : descriptor(dir);
	OBJECT_ATTRIBUTES oa{sizeof(oa), parent,
			     &path,      OBJ_CASE_INSENSITIVE | objDontReparse,
			     sd.get(),   nullptr};
	IO_STATUS_BLOCK io{};
	HANDLE result = nullptr;
	constexpr ULONG syncNonAlert = 0x20, openReparse = 0x00200000;
	constexpr ULONG directoryFile = 0x1, nonDirectoryFile = 0x40;
	const auto status = native().create(
		&result, access, &oa, &io, nullptr, FILE_ATTRIBUTE_NORMAL,
		sharePinned, static_cast<ULONG>(mode),
		syncNonAlert | openReparse |
			(dir ? directoryFile : nonDirectoryFile),
		nullptr, 0);
	if (status < 0) {
		const auto code = native().win32(status);
		if (optional && (code == ERROR_FILE_NOT_FOUND ||
				 code == ERROR_PATH_NOT_FOUND))
			return {};
		fail(L"Open " + display_path(parent) + L"\\" + name, code);
	}
	Handle handle(result);
	attributes(handle, display_path(parent) + L"\\" + name);
	return handle;
}

// Holding these handles without FILE_SHARE_DELETE pins the opened ancestors
// for the transaction; all child operations remain relative to these handles.
class PinnedPaths {
public:
	HANDLE absolute(const std::wstring &path)
	{
		if (path.size() < 3 || !iswalpha(path[0]) || path[1] != L':' ||
		    path[2] != L'\\' ||
		    GetDriveTypeW(path.substr(0, 3).c_str()) != DRIVE_FIXED)
			fail(L"Expected a local absolute install directory",
			     ERROR_INVALID_NAME);
		const auto root = path.substr(0, 3);
		Handle drive(CreateFileW(root.c_str(), dirRead, sharePinned,
					 nullptr, OPEN_EXISTING,
					 FILE_FLAG_BACKUP_SEMANTICS |
						 FILE_FLAG_OPEN_REPARSE_POINT,
					 nullptr));
		if (!drive)
			fail(L"Open volume " + root);
		attributes(drive, root);
		HANDLE parent = keep(std::move(drive));
		for (size_t start = 3; start < path.size();) {
			const auto end = path.find(L'\\', start);
			parent = child(parent, path.substr(start, end - start));
			if (end == std::wstring::npos)
				break;
			start = end + 1;
		}
		return parent;
	}

	HANDLE child(HANDLE parent, const std::wstring &name,
		     OpenMode mode = OpenMode::existing, bool optional = false)
	{
		return parent ? keep(open(parent, name, dirRead, true, mode,
					  optional))
			      : nullptr;
	}

private:
	HANDLE keep(Handle handle)
	{
		const HANDLE result = handle;
		if (handle)
			pins.push_back(std::move(handle));
		return result;
	}
	std::vector<Handle> pins;
};

bool trusted_sid(PSID sid)
{
	if (IsWellKnownSid(sid, WinLocalSystemSid) ||
	    IsWellKnownSid(sid, WinBuiltinAdministratorsSid))
		return true;
	LPWSTR str = nullptr;
	if (!ConvertSidToStringSidW(sid, &str))
		fail(L"Read the file security identifier");
	LocalPtr memory(str);
	// Windows Modules Installer may own system-managed directory entries.
	return std::wstring(str) ==
	       L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464";
}

void check_acl(HANDLE handle, const std::wstring &label, DWORD denied,
	       bool trustedOwner)
{
	PSID owner = nullptr;
	PACL acl = nullptr;
	PSECURITY_DESCRIPTOR sd = nullptr;
	const DWORD error = GetSecurityInfo(
		handle, SE_FILE_OBJECT,
		OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner,
		nullptr, &acl, nullptr, &sd);
	LocalPtr memory(sd);
	if (error != ERROR_SUCCESS)
		fail(L"GetSecurityInfo " + display_path(handle), error);
	const auto path = display_path(handle);
	if (!owner || !acl)
		fail(L"POLICY: missing owner or unrestricted DACL on " + path,
		     ERROR_ACCESS_DENIED);
	if (trustedOwner && !trusted_sid(owner))
		fail(L"POLICY: payload owner " + sid_text(owner) +
			     L" is not trusted on " + path,
		     ERROR_ACCESS_DENIED);

	for (DWORD i = 0; i < acl->AceCount; ++i) {
		void *entry = nullptr;
		if (!GetAce(acl, i, &entry))
			fail(L"Read permissions of " + label);
		const auto *header = static_cast<ACE_HEADER *>(entry);
		if (header->AceFlags & INHERIT_ONLY_ACE ||
		    header->AceType == ACCESS_DENIED_ACE_TYPE)
			continue;
		if (header->AceType != ACCESS_ALLOWED_ACE_TYPE)
			fail(L"Unsupported permissions on " + label,
			     ERROR_ACCESS_DENIED);
		auto *ace = static_cast<ACCESS_ALLOWED_ACE *>(entry);
		DWORD rights = ace->Mask;
		GENERIC_MAPPING map{FILE_GENERIC_READ, FILE_GENERIC_WRITE,
				    FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
		MapGenericMask(&rights, &map);
		if ((rights & denied) && !trusted_sid(&ace->SidStart)) {
			wchar_t mask[24]{};
			swprintf_s(mask, L"0x%08lX", rights & denied);
			fail(L"An ordinary account can modify or replace " +
				     label + L" [" + path + L"]; POLICY: ACE " +
				     std::to_wstring(i) + L", SID " +
				     sid_text(&ace->SidStart) +
				     L", disallowed rights " + mask,
			     ERROR_ACCESS_DENIED);
		}
	}
}

constexpr DWORD mutableRights =
	FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_ATTRIBUTES |
	FILE_WRITE_EA | FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER;

Handle open_log(PinnedPaths &pins, const std::wstring &directory)
{
	const HANDLE parent = pins.absolute(directory);
	check_acl(parent, L"setup log directory", mutableRights, true);
	auto file = open(parent, L"payload.log", fileEdit | FILE_WRITE_DATA,
			 false, OpenMode::fresh);
	const wchar_t bom = 0xFEFF;
	DWORD written = 0;
	if (!WriteFile(file, &bom, sizeof(bom), &written, nullptr) ||
	    written != sizeof(bom))
		fail(L"Initialize payload.log", ERROR_WRITE_FAULT);
	return file;
}

struct Entry {
	std::wstring name;
	bool dir;
};

std::vector<Entry> list(HANDLE directory)
{
	std::vector<Entry> results;
	std::vector<BYTE> buffer(65536);
	auto type = FileIdBothDirectoryRestartInfo;
	while (GetFileInformationByHandleEx(directory, type, buffer.data(),
					    static_cast<DWORD>(buffer.size()))) {
		type = FileIdBothDirectoryInfo;
		const BYTE *cursor = buffer.data();
		for (;;) {
			const auto *info =
				reinterpret_cast<const FILE_ID_BOTH_DIR_INFO *>(
					cursor);
			std::wstring name(info->FileName,
					  info->FileNameLength /
						  sizeof(wchar_t));
			if (name != L"." && name != L"..")
				results.push_back(
					{std::move(name),
					 (info->FileAttributes &
					  FILE_ATTRIBUTE_DIRECTORY) != 0});
			if (!info->NextEntryOffset)
				break;
			cursor += info->NextEntryOffset;
		}
	}
	if (GetLastError() != ERROR_NO_MORE_FILES)
		fail(L"List payload directory");
	return results;
}

void copy(HANDLE source, HANDLE dest, bool directory)
{
	if (directory) {
		for (const auto &item : list(source)) {
			auto from = open(source, item.name,
					 item.dir ? dirRead : fileRead,
					 item.dir);
			auto to = open(dest, item.name,
				       item.dir ? dirEdit
						: fileEdit | FILE_WRITE_DATA,
				       item.dir, OpenMode::fresh);
			copy(from, to, item.dir);
		}
		return;
	}
	std::array<char, 65536> buffer;
	for (;;) {
		DWORD got = 0, put = 0;
		if (!ReadFile(source, buffer.data(),
			      static_cast<DWORD>(buffer.size()), &got, nullptr))
			fail(L"ReadFile staged payload " +
			     display_path(source));
		if (!got)
			return;
		if (!WriteFile(dest, buffer.data(), got, &put, nullptr))
			fail(L"WriteFile SE.Live payload " +
			     display_path(dest));
		if (put != got)
			fail(L"Write complete SE.Live payload",
			     ERROR_WRITE_FAULT);
	}
}

void remove(HANDLE handle, bool directory)
{
	if (directory) {
		for (const auto &item : list(handle)) {
			// A redirected entry never becomes a traversal target.
			auto child = open(handle, item.name,
					  item.dir ? dirEdit : fileEdit,
					  item.dir);
			remove(child, item.dir);
		}
	}
	FILE_DISPOSITION_INFO info{TRUE};
	if (!SetFileInformationByHandle(handle, FileDispositionInfo, &info,
					sizeof(info)))
		fail(L"Remove retired SE.Live entry " + display_path(handle));
}

void rename(HANDLE opened, HANDLE parent, const std::wstring &name)
{
	check_name(name);
	const auto bytes = name.size() * sizeof(wchar_t);
	std::vector<BYTE> buf(sizeof(FILE_RENAME_INFO) + bytes);
	auto *info = reinterpret_cast<FILE_RENAME_INFO *>(buf.data());
	info->ReplaceIfExists = FALSE;
	info->RootDirectory = parent;
	info->FileNameLength = static_cast<DWORD>(bytes);
	memcpy(info->FileName, name.data(), bytes);
	IO_STATUS_BLOCK io{};
	const auto status =
		native().set(opened, &io, info, static_cast<ULONG>(buf.size()),
			     static_cast<FILE_INFORMATION_CLASS>(10));
	if (status < 0)
		fail(L"Rename " + display_path(opened) + L" -> " +
			     display_path(parent) + L"\\" + name,
		     native().win32(status));
}

std::wstring token()
{
	GUID guid{};
	wchar_t str[40]{};
	if (FAILED(CoCreateGuid(&guid)) ||
	    !StringFromGUID2(guid, str, _countof(str)))
		fail(L"Generate a private staging name", ERROR_GEN_FAILURE);
	return str;
}

class Transaction {
	struct Change {
		HANDLE parent;
		bool dir;
		std::wstring name;
		std::wstring stage;
		std::wstring backup;
		Handle before;
		Handle after;
		bool backedUp = false;
		bool published = false;
	};

public:
	void add(HANDLE parent, const std::wstring &name, bool directory,
		 HANDLE source = nullptr)
	{
		prepare(parent, name, directory, source, true);
	}

	void retire_competing_modules(HANDLE legacyBin)
	{
		// Only retire known module entry points, never their support files.
		prepare(legacyBin, library, false, nullptr, false);
		for (const auto *name : legacyModuleAliases)
			prepare(legacyBin, name, false, nullptr, false);
	}

private:
	void prepare(HANDLE parent, const std::wstring &name, bool directory,
		     HANDLE source, bool requireTrustedEntry)
	{
		if (!parent)
			return;
		Change change{parent,
			      directory,
			      name,
			      L".selive-stage-" + token(),
			      L".selive-retired-" + token(),
			      {},
			      {}};
		change.before = open(parent, name,
				     directory ? dirEdit : fileEdit, directory,
				     OpenMode::existing, true);
		if (change.before && requireTrustedEntry)
			check_acl(change.before, name, mutableRights, true);
		if (!change.before && !source)
			return;
		check_acl(parent, L"parent of " + name, FILE_DELETE_CHILD,
			  false);
		changes.push_back(std::move(change));
		auto &edit = changes.back();
		if (source) {
			edit.after = open(parent, edit.stage,
					  directory
						  ? dirEdit
						  : fileEdit | FILE_WRITE_DATA,
					  directory, OpenMode::fresh);
			copy(source, edit.after, directory);
		}
	}

public:
	void commit()
	{
		for (auto &edit : changes) {
			if (edit.before) {
				log_line(L"[backup] " +
					 display_path(edit.before) + L" -> " +
					 edit.backup);
				rename(edit.before, edit.parent, edit.backup);
				edit.backedUp = true;
			}
			if (edit.after) {
				log_line(L"[publish] " +
					 display_path(edit.parent) + L"\\" +
					 edit.name);
				rename(edit.after, edit.parent, edit.name);
				edit.published = true;
			}
		}
		committed = true;
	}

	~Transaction()
	{
		for (auto it = changes.rbegin(); it != changes.rend(); ++it) {
			auto &edit = *it;
			if (!committed && edit.published)
				try_operation(
					[&] {
						rename(edit.after, edit.parent,
						       edit.stage);
					},
					L"Rollback new " + edit.name);
			if (!committed && edit.backedUp)
				try_operation(
					[&] {
						rename(edit.before, edit.parent,
						       edit.name);
					},
					L"Restore " + edit.name);
			if (!committed && edit.after)
				try_operation(
					[&] { remove(edit.after, edit.dir); },
					L"Clean staging " + edit.name);
			if (committed && edit.before)
				try_operation(
					[&] { remove(edit.before, edit.dir); },
					L"Clean retired " + edit.name);
		}
	}

private:
	template<class Fn>
	static void try_operation(Fn fn, const std::wstring &label)
	{
		try {
			fn();
			log_line(L"[cleanup/rollback] " + label +
				 L": succeeded");
		} catch (const Failure &error) {
			log_line(L"[cleanup/rollback] " + label + L": failed");
			report(error);
		}
	}
	bool committed = false;
	std::vector<Change> changes;
};

std::wstring known_program_data()
{
	PWSTR path = nullptr;
	if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr,
					&path)))
		fail(L"Locate ProgramData", ERROR_PATH_NOT_FOUND);
	const std::wstring result(path);
	CoTaskMemFree(path);
	return result;
}

std::wstring executable_directory()
{
	std::wstring path(32768, L'\0');
	const DWORD len = GetModuleFileNameW(nullptr, path.data(),
					     static_cast<DWORD>(path.size()));
	if (!len || len >= path.size())
		fail(L"Locate the installer payload");
	path.resize(len);
	return path.substr(0, path.find_last_of(L'\\'));
}

bool matches_module_file(const std::wstring &name)
{
	for (const auto *component :
	     {library, L"obs-streamelements-core.pdb",
	      L"obs-streamelements-set-machine-config.exe",
	      L"obs-streamelements-set-machine-config.pdb",
	      L"obs-streamelements-core-streamelements-restore-script-host.exe",
	      L"obs-streamelements-core-streamelements-restore-script-host.pdb",
	      L"sentry-crash.exe", L"se-crash-wer.dll", L"sentry-wer.dll"})
		if (name == component)
			return true;
	return false;
}

int install(const std::wstring &layout, const std::wstring &obs,
	    const std::wstring &programData)
{
	log_line(L"Payload layout=" + layout + L"; OBS=" + obs +
		 L"; ProgramData=" + programData);
	const bool modern = layout == L"modern";
	const bool uninstall = layout == L"remove";
	if (!modern && !uninstall && layout != L"legacy")
		fail(L"Unknown installer layout", ERROR_INVALID_PARAMETER);

	PinnedPaths pins;
	const HANDLE selected = pins.absolute(obs);
	const HANDLE legacyPlugins =
		pins.child(selected, L"obs-plugins", OpenMode::existing, true);
	const HANDLE legacyBin =
		pins.child(legacyPlugins, L"64bit", OpenMode::existing, true);
	// Modern setup installs packaged data. The old data tree contains no
	// discoverable module, so do not open it or schedule it for cleanup.
	const HANDLE legacyDataRoot = modern ? nullptr
					     : pins.child(selected, L"data",
							  OpenMode::existing,
							  true);
	const HANDLE legacyData = pins.child(legacyDataRoot, L"obs-plugins",
					     OpenMode::existing, true);
	const HANDLE sharedRoot = pins.absolute(programData);
	const auto mode = modern ? OpenMode::ensure : OpenMode::existing;
	const HANDLE sharedObs =
		pins.child(sharedRoot, L"obs-studio", mode, !modern);
	const HANDLE modernRoot =
		pins.child(sharedObs, L"plugins", mode, !modern);
	Transaction tx;
	try {
		const auto retire_legacy = [&](bool keepCurrent) {
			// These are SE.Live names in OBS's shared legacy bin directory.
			// Do not remove generic helpers unless an SE.Live DLL was there.
			const bool hadModule = !keepCurrent && legacyBin &&
					       open(legacyBin, library,
						    fileRead, false,
						    OpenMode::existing, true);
			if (!keepCurrent) {
				tx.add(legacyBin, library, false);
				tx.add(legacyData, module, true);
				for (const auto *name :
				     {L"obs-streamelements-core.pdb",
				      L"obs-streamelements-set-machine-config.exe",
				      L"obs-streamelements-set-machine-config.pdb",
				      L"obs-streamelements-core-streamelements-restore-script-host.exe",
				      L"obs-streamelements-core-streamelements-restore-script-host.pdb"})
					tx.add(legacyBin, name, false);
				if (hadModule)
					for (const auto *name :
					     {L"sentry-crash.exe",
					      L"se-crash-wer.dll",
					      L"sentry-wer.dll"})
						tx.add(legacyBin, name, false);
			}
			for (const auto *name : legacyModuleAliases)
				tx.add(legacyBin, name, false);
			for (const auto *name :
			     {L"obs-streamelements.qt5.dymod",
			      L"obs-streamelements-core.qt5.dymod",
			      L"obs-streamelements.qt6.dymod",
			      L"obs-streamelements-core.qt6.dymod",
			      L"obs-streamelements-core.dll.selive-old"})
				tx.add(legacyBin, name, false);
		};
		if (modern) {
			const HANDLE input = pins.child(
				pins.absolute(executable_directory()),
				L"payload");
			tx.add(modernRoot, module, true, input);
			tx.retire_competing_modules(legacyBin);
		} else if (uninstall) {
			tx.add(modernRoot, module, true);
			retire_legacy(false);
		} else {
			if (!legacyBin || !legacyData)
				fail(L"Missing OBS legacy plug-in directories",
				     ERROR_PATH_NOT_FOUND);
			// Legacy files go in OBS's own tree, not the shared flat
			// layout. Do not mix our files with a writable OBS tree.
			for (const auto dir :
			     {selected, legacyPlugins, legacyBin,
			      legacyDataRoot, legacyData})
				check_acl(dir, L"OBS installation",
					  mutableRights, true);
			const HANDLE input = pins.child(
				pins.absolute(executable_directory()),
				L"payload");
			const HANDLE data = pins.child(input, L"data");
			tx.add(legacyData, module, true, data);
			bool haveModule = false;
			for (const auto &entry : list(input)) {
				if (entry.dir ||
				    !matches_module_file(entry.name))
					continue;
				if (entry.name == library) {
					haveModule = true;
					continue;
				}
				auto src = open(input, entry.name, fileRead,
						false);
				tx.add(legacyBin, entry.name, false, src);
			}
			if (!haveModule)
				fail(L"Missing SE.Live module in setup payload",
				     ERROR_FILE_NOT_FOUND);
			auto src = open(input, library, fileRead, false);
			tx.add(legacyBin, library, false, src);
			tx.add(modernRoot, module, true);
			retire_legacy(true);
		}
		tx.commit();
	} catch (const Failure &error) {
		report(error); // Preserve the first failure before rollback reports.
		return 1;
	}
	return 0;
}
} // namespace

int wmain(int argc, wchar_t **argv)
{
	PinnedPaths logPins;
	Handle logHandle;
	try {
#ifdef SE_PAYLOAD_FIXTURE
		const int required = 4;
#else
		const int required = 3;
#endif
		if (argc != required && argc != required + 1)
			return 2;
		if (argc == required + 1 && *argv[required]) {
			try {
				logHandle = open_log(logPins, argv[required]);
				logFile = logHandle;
			} catch (const Failure &error) {
				log_line(
					L"WARNING: Could not create payload.log; continuing with setup Details.");
				report(error);
			}
		}
#ifdef SE_PAYLOAD_FIXTURE
		const int result = install(argv[1], argv[2], argv[3]);
#else
		const int result =
			install(argv[1], argv[2], known_program_data());
#endif
		if (result)
			return result;
		log_line(L"SE.Live " + std::wstring(argv[1]) +
			 L" payload operation completed.");
		return 0;
	} catch (const Failure &error) {
		report(error);
		return 1;
	} catch (const std::exception &) {
		log_line(
			L"ERROR: Could not finish the SE.Live payload operation (unexpected exception).");
		return 1;
	}
}
