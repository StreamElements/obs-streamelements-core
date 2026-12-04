#include "SEConfig.hpp"
#include "Version.hpp"
#include <obs-frontend-api.h>
#include <obs.h>

SEConfig::SEConfig(SEConfig::Private) : m_config(nullptr) {}

std::shared_ptr<SEConfig> SEConfig::Create()
{
	return std::make_shared<SEConfig>(SEConfig::Private());
}

void SEConfig::CloseAndPreventFurtherReopens()
{
	std::lock_guard lock(m_configMutex);
	if (m_closed)
		return;

	SaveConfigLocked();

	if (m_config) {
		config_close(SETRACE_DECREF(m_config));

		m_config = nullptr;
	}

	m_closed = true;
}

SEConfig::~SEConfig()
{
	// Idempotent: CloseAndPreventFurtherReopens() has normally run
	// already, from Shutdown(). This is the path for an instance that
	// never got that far -- a test, or a start-up that failed before
	// Shutdown().
	CloseAndPreventFurtherReopens();
}

config_t *SEConfig::GetConfigLocked()
{
	// Closed for good; see CloseAndPreventFurtherReopens(). Re-opening
	// here would create a second file handle after the final save, and
	// nothing would ever close it.
	if (m_closed)
		return nullptr;

	if (m_config)
		return m_config;

	char *configDir = obs_module_config_path("");

	// Both checks are load-bearing: obs_module_config_path() returns null
	// when the module has no config path, and the trim below writes to
	// index -1 when it returns an empty string.
	if (configDir) {
		const size_t configDirLength = strlen(configDir);

		if (configDirLength)
			configDir[configDirLength - 1] = 0; // remove last char

		os_mkdirs(configDir);
		bfree(configDir);
	}

	char *configPath = obs_module_config_path(CONFIG_FILE_NAME);

	const int openResult = configPath ? config_open(&m_config, configPath,
							CONFIG_OPEN_ALWAYS)
					  : CONFIG_ERROR;

	if (openResult != CONFIG_SUCCESS || !m_config) {
		//
		// config_open() leaves m_config null when it fails, and this
		// function handed that straight back to callers, every one of
		// which passes it to libobs -- which dereferences it at
		// config->mutex without a null check. That is an access
		// violation reading 0x18, on the start-up path, so OBS could
		// not finish launching at all (CORE-1900, SELIVE-8A).
		//
		// CONFIG_OPEN_ALWAYS creates the file when it is missing, so
		// reaching here means libobs could neither read nor create it:
		// a read-only or unreachable profile directory, a path past
		// MAX_PATH, a full disk.
		//
		blog(LOG_ERROR,
		     "obs-streamelements-core: config: could not open '%s' (%d); continuing with settings that will not be saved",
		     configPath ? configPath : "(no config path)", openResult);

		m_config = nullptr;

		// An empty in-memory config keeps every reader and writer
		// working against the defaults below rather than crashing. It
		// has no file, which is why SaveConfig() skips it.
		if (config_open_string(&m_config, "") != CONFIG_SUCCESS)
			m_config = nullptr;

		m_configIsMemoryOnly = !!m_config;
	}

	if (configPath)
		bfree(configPath);

	if (!m_config)
		return nullptr;

	SETRACE_ADDREF(m_config);

	config_set_default_uint(m_config, "Header", "Version",
				STREAMELEMENTS_PLUGIN_VERSION);
	config_set_default_uint(m_config, "Startup", "Flags",
				STARTUP_FLAGS_ONBOARDING_MODE);
	config_set_default_string(m_config, "Startup", "State", "");
	config_set_default_bool(m_config, "Startup", "ShowBuiltInMenuItems",
				true);

	return m_config;
}

void SEConfig::SaveConfig()
{
	std::lock_guard lock(m_configMutex);
	SaveConfigLocked();
}

void SEConfig::SaveConfigLocked()
{
	if (!m_config) return;

	// The in-memory fallback has no file. config_save_safe() does not check
	// for that: it would write ".tmp" and ".bak" into whatever the process
	// working directory happens to be.
	if (m_configIsMemoryOnly)
		return;

	config_set_uint(m_config, "Header", "Version", STREAMELEMENTS_PLUGIN_VERSION);

	config_save_safe(m_config, "tmp", "bak");
}

void SEConfig::SaveCrashReportContact(const char *name, const char *value)
{
	// The crashing thread (or another suspended thread) may already hold
	// the config lock. QMutex::tryLock() also safely fails on reentry by
	// the owner. The contact is still included in this crash report.
	std::unique_lock lock(m_configMutex, std::try_to_lock);
	if (!lock)
		return;

	WriteStringLocked("CrashReporting", name, value);
	SaveConfigLocked();
}

std::string SEConfig::GetHeapAnalyticsAppId()
{
	std::string result = "413792583";

#ifdef WIN32
	const char* REG_KEY_PATH = "SOFTWARE\\StreamElements";
	const char* REG_VALUE_NAME = "HeapAnalyticsAppId";

	DWORD bufLen = 16384;
	char* buffer = new char[bufLen];

	if (ERROR_SUCCESS != RegGetValueA(
		HKEY_LOCAL_MACHINE,
		REG_KEY_PATH,
		REG_VALUE_NAME,
		RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY,
		NULL,
		buffer,
		&bufLen)) {
		if (ERROR_SUCCESS == RegGetValueA(
			HKEY_LOCAL_MACHINE,
			REG_KEY_PATH,
			REG_VALUE_NAME,
			RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY,
			NULL,
			buffer,
			&bufLen)) {
			if (buffer[0]) {
				result = buffer;
			}
		}
	}
	else {
		if (buffer[0]) {
			result = buffer;
		}
	}

	delete[] buffer;
#endif

	return result;
}

static bool isSecureFilename(std::string filename) {
	if (filename == ".")
		return false;

	if (filename == "..")
		return false;

	if (strstr(filename.c_str(), "/"))
		return false;

	if (strstr(filename.c_str(), "\\"))
		return false;

	return true;
}

std::string SEConfig::GetScopedConfigStorageRootPath()
{
	std::string root;

	char *configDir = obs_module_config_path("");

	// Same two traps as in GetConfigLocked(): a null path, and a trim that
	// writes to index -1 on an empty one.
	if (configDir) {
		const size_t configDirLength = strlen(configDir);

		if (configDirLength)
			configDir[configDirLength - 1] = 0; // remove last char

		root = configDir;
		bfree(configDir);
	}

	root += "/scoped_config_storage";

#ifdef _WIN32
	char* path = os_get_abs_path_ptr(root.c_str());

	// Null when the path cannot be resolved; assigning it to a std::string
	// is undefined.
	if (path) {
		root = path;
		bfree(path);
	}
#endif

	return root;
}

bool SEConfig::GetScopedTextFileFolderPath(
	std::string scope,
	std::string container,
	std::string &result)
{
	if (!isSecureFilename(scope))
		return false;

	if (!isSecureFilename(container))
		return false;

	std::string root = GetScopedConfigStorageRootPath();
	root += "/";
	root += scope;
	root += "/";
	root += container;

#ifdef _WIN32
	char *abs = os_get_abs_path_ptr(root.c_str());
	result = abs;
	bfree(abs);
#else
	result = root;
#endif

	return true;
}

bool SEConfig::ReadScopedTextFile(std::string scope,
					      std::string container,
					      std::string filename,
					      std::string &result)
{
	if (!isSecureFilename(filename))
		return false;

	std::string root;
	if (!GetScopedTextFileFolderPath(scope, container, root))
		return false;

	os_mkdirs(root.c_str());

	std::string path = root + "/" + filename;

	if (!os_file_exists(path.c_str()))
		return false;

	char *data = os_quick_read_utf8_file(path.c_str());

	if (!data)
		return false;

	result = data;

	bfree(data);

	return true;
}

bool SEConfig::WriteScopedTextFile(std::string scope,
					       std::string container,
					       std::string filename,
					       std::string content)
{
	if (!isSecureFilename(filename))
		return false;

	std::string root;
	if (!GetScopedTextFileFolderPath(scope, container, root))
		return false;

	os_mkdirs(root.c_str());

	std::string path = root + "/" + filename;

	os_quick_write_utf8_file(path.c_str(), content.c_str(), content.size(),
				 true);

	return true;
}

bool SEConfig::RemoveScopedFile(std::string scope,
						std::string container,
						std::string filename)
{
	if (!isSecureFilename(filename))
		return false;

	std::string root;
	if (!GetScopedTextFileFolderPath(scope, container, root))
		return false;

	os_mkdirs(root.c_str());

	std::string path = root + "/" + filename;

	if (!os_file_exists(path.c_str()))
		return false;

	return (os_unlink(path.c_str()) == 0);
}

bool SEConfig::ReadScopedFilesList(std::string scope,
					       std::string container,
					       std::string pattern,
					       std::vector<std::string> &result)
{
	std::string root;
	if (!GetScopedTextFileFolderPath(scope, container, root))
		return false;

	os_mkdirs(root.c_str());

	std::string path = root + "/" + pattern;

	os_glob_t *glob;
	if (os_glob(path.c_str(), 0, &glob) != 0)
		return false;

	for (size_t i = 0; i < glob->gl_pathc; i++) {
		struct os_globent ent = glob->gl_pathv[i];

		if (ent.directory)
			continue;

		QFile file(ent.path);

		result.push_back(file.fileName().toStdString());
	}

	os_globfree(glob);

	return true;
}

void SEConfig::ReadScopedJsonFile(
	CefRefPtr<CefValue> input,
	CefRefPtr<CefValue>& output)
{
	output->SetNull();

	if (input->GetType() != VTYPE_DICTIONARY)
		return;

	auto d = input->GetDictionary();

	if (!d->HasKey("scope") || !d->HasKey("container") ||
	    !d->HasKey("item"))
		return;

	if (d->GetType("scope") != VTYPE_STRING ||
	    d->GetType("container") != VTYPE_STRING ||
	    d->GetType("item") != VTYPE_STRING)
		return;

	std::string scope = d->GetString("scope");
	std::string container = d->GetString("container");
	std::string file = d->GetString("item").ToString() + ".json";

	std::string resultText;
	if (!ReadScopedTextFile(scope, container, file, resultText))
		return;

	auto r = CefDictionaryValue::Create();

	auto result = CefParseJSON(resultText, JSON_PARSER_ALLOW_TRAILING_COMMAS);

	if (!result.get())
		return;

	if (!result->IsValid())
		return;

	r->SetString("scope", scope);
	r->SetString("container", container);
	r->SetString("item",
		     file.substr(0, file.size() - 5)); // remove ".json" suffix
	r->SetValue("content", result);

	output->SetDictionary(r);
}

void SEConfig::WriteScopedJsonFile(
	CefRefPtr<CefValue> input,
	CefRefPtr<CefValue>& output)
{
	output->SetNull();

	if (input->GetType() != VTYPE_DICTIONARY)
		return;

	auto d = input->GetDictionary();

	if (!d->HasKey("scope") || !d->HasKey("container") ||
	    !d->HasKey("item") || !d->HasKey("content"))
		return;

	if (d->GetType("scope") != VTYPE_STRING ||
	    d->GetType("container") != VTYPE_STRING ||
	    d->GetType("item") != VTYPE_STRING)
		return;

	std::string scope = d->GetString("scope");
	std::string container = d->GetString("container");
	std::string file = d->GetString("item").ToString() + ".json";
	std::string content = CefWriteJSON(d->GetValue("content"), JSON_WRITER_PRETTY_PRINT).ToString();

	if (!WriteScopedTextFile(scope, container, file, content))
		return;

	auto r = CefDictionaryValue::Create();

	r->SetString("scope", scope);
	r->SetString("container", container);
	r->SetString("item",
		     file.substr(0, file.size() - 5)); // remove ".json" suffix
	r->SetValue("content", d->GetValue("content"));

	output->SetDictionary(r);
}

void SEConfig::ReadScopedJsonFilesList(
	CefRefPtr<CefValue> input,
	CefRefPtr<CefValue>& output)
{
	output->SetNull();

	if (input->GetType() != VTYPE_DICTIONARY)
		return;

	auto d = input->GetDictionary();

	if (!d->HasKey("scope") || !d->HasKey("container"))
		return;

	if (d->GetType("scope") != VTYPE_STRING ||
	    d->GetType("container") != VTYPE_STRING)
		return;

	std::string scope = d->GetString("scope");
	std::string container = d->GetString("container");

	std::vector<std::string> result;
	if (!ReadScopedFilesList(scope, container, "*.json", result))
		return;

	auto r = CefListValue::Create();

	for (auto path : result) {
		auto f = CefDictionaryValue::Create();

		std::string file =
			path.substr(path.find_last_of("/\\") + 1);

		f->SetString("item", file.substr(0, file.size() - 5)); // remove ".json" suffix
		f->SetString("scope", scope);
		f->SetString("container", container);
		f->SetInt("contentLength", os_get_file_size(path.c_str()));

		r->SetDictionary(r->GetSize(), f);
	}

	output->SetList(r);
}

void SEConfig::RemoveScopedJsonFile(
	CefRefPtr<CefValue> input,
	CefRefPtr<CefValue>& output)
{
	output->SetNull();

	if (input->GetType() != VTYPE_DICTIONARY)
		return;

	auto d = input->GetDictionary();

	if (!d->HasKey("scope") || !d->HasKey("container") ||
	    !d->HasKey("item"))
		return;

	if (d->GetType("scope") != VTYPE_STRING ||
	    d->GetType("container") != VTYPE_STRING ||
	    d->GetType("item") != VTYPE_STRING)
		return;

	std::string scope = d->GetString("scope");
	std::string container = d->GetString("container");
	std::string file = d->GetString("item").ToString() + ".json";

	if (!RemoveScopedFile(scope, container, file))
		return;

	auto r = CefDictionaryValue::Create();

	r->SetString("scope", scope);
	r->SetString("container", container);
	r->SetString("item",
		     file.substr(0, file.size() - 5)); // remove ".json" suffix

	output->SetDictionary(r);
}
