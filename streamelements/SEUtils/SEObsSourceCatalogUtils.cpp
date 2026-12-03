#include "SEObsSourceCatalogUtils.hpp"

#include "SEObsDataUtils.hpp"
#include "SEStringUtils.hpp"

#include "../SETrace.hpp"

// OBSDataAutoRelease and friends, the RAII wrappers
#include <obs.hpp>
#include <obs-module.h>

#include <util/platform.h>

#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>
#include <cstdint>

static inline const char *safe_str(const char *s,
				   const char *defaultValue = "(NULL)")
{
	if (s == NULL)
		return defaultValue;
	else
		return s;
}

static bool MatchesAvailableSourceType(const char *id, uint32_t requestedFlags)
{
	const auto flags = obs_get_source_output_flags(id);
	return (flags & OBS_SOURCE_CAP_DISABLED) == 0 &&
	       (flags & requestedFlags) != 0;
}

static void SerializeAvailableInputCatalog(CefRefPtr<CefValue> &output,
					   uint32_t requestedFlags)
{
	auto list = CefListValue::Create();

	// A catalog entry is a registered type, not a probe instance. In
	// particular, svg-source's create callback tries to read its shader and
	// can crash when the installation has missing data (SELIVE-298).
	const char *id;
	const char *unversionedId;
	for (size_t idx = 0; obs_enum_input_types2(idx, &id, &unversionedId);
	     ++idx) {
		if (!MatchesAvailableSourceType(id, requestedFlags))
			continue;

		auto item = CefDictionaryValue::Create();
		SerializeObsSourceType(id, unversionedId, OBS_SOURCE_TYPE_INPUT,
				       item);
		list->SetDictionary(list->GetSize(), item);
	}

	// A Scene is insertable in a video catalog but not enumerated as an
	// input type. Keep the existing video-initialized requirement.
	obs_video_info video;
	if ((requestedFlags & OBS_SOURCE_VIDEO) && obs_get_video_info(&video) &&
	    MatchesAvailableSourceType("scene", requestedFlags)) {
		auto item = CefDictionaryValue::Create();
		SerializeObsSourceType("scene", "scene", OBS_SOURCE_TYPE_SCENE,
				       item);
		list->SetDictionary(list->GetSize(), item);
	}

	output->SetList(list);
}

static void SerializeAvailableFilterCatalog(CefRefPtr<CefValue> &output,
					    uint32_t requestedFlags)
{
	static std::shared_mutex mutex;
	static std::map<std::string, CefRefPtr<CefDictionaryValue>> cache;

	std::unique_lock guard(mutex);
	auto list = CefListValue::Create();
	const char *id;
	for (size_t idx = 0; obs_enum_filter_types(idx, &id); ++idx) {
		if (!MatchesAvailableSourceType(id, requestedFlags))
			continue;

		const auto cached = cache.find(id);
		if (cached != cache.end()) {
			list->SetDictionary(list->GetSize(), cached->second);
			continue;
		}

		// OBS's filter enumeration does not expose unversioned IDs.
		// Keep the existing filter catalog path separate from inputs.
		OBSDataAutoRelease settings =
			SETRACE_SCOPEREF(obs_data_create());
		OBSSourceAutoRelease filter =
			SETRACE_SCOPEREF(obs_source_create_private(
				id, CreateGloballyUniqueIdString().c_str(),
				settings));
		if (!filter ||
		    obs_source_get_type(filter) != OBS_SOURCE_TYPE_FILTER)
			continue;

		auto item = CefDictionaryValue::Create();
		SerializeObsSource(filter, item, false, false);
		list->SetDictionary(list->GetSize(), item);
		cache[id] = item;
	}
	output->SetList(list);
}

static void SerializeExistingSources(
	CefRefPtr<CefValue> &output, uint32_t requireAnyOfOutputFlagsMask,
	uint32_t requireOutputFlagsMask,
	std::vector<obs_source_type> requireSourceTypes,
	bool serializeProperties)
{
	struct local_context_t {
		CefRefPtr<CefListValue> list;
		uint32_t requireAnyOfOutputFlagsMask;
		uint32_t requireOutputFlagsMask;
		std::vector<obs_source_type> requireSourceTypes;
		bool serializeProperties;
	};

	local_context_t local_context;

	local_context.list = CefListValue::Create();
	local_context.requireAnyOfOutputFlagsMask = requireAnyOfOutputFlagsMask;
	local_context.requireOutputFlagsMask = requireOutputFlagsMask;
	local_context.requireSourceTypes = requireSourceTypes;
	local_context.serializeProperties = serializeProperties;

	auto process = [](void *param, obs_source_t *source) -> bool {
		auto context = (local_context_t *)param;

		if (obs_source_removed(source)) {
			// Skip sources which have been marked removed
			return true;
		}

		// Get source caps
		uint32_t sourceCaps = obs_source_get_output_flags(source);

		obs_source_type sourceType = obs_source_get_type(source);

		bool hasRequiredSourceType = false;
		for (auto requireType : context->requireSourceTypes) {
			if (requireType == sourceType) {
				hasRequiredSourceType = true;
				break;
			}
		}

		// If source has video
		if ((sourceCaps & context->requireOutputFlagsMask) ==
			    context->requireOutputFlagsMask &&
		    (sourceCaps & context->requireAnyOfOutputFlagsMask) != 0L &&
		    hasRequiredSourceType) {
			// Create source response dictionary
			CefRefPtr<CefDictionaryValue> dic =
				CefDictionaryValue::Create();

			SerializeObsSource(source, dic, true,
					   context->serializeProperties);

			// Append dictionary to response list
			context->list->SetDictionary(context->list->GetSize(),
						     dic);
		} else {
			blog(LOG_INFO, "Skipping source '%s' ('%s')",
			     obs_source_get_id(source),
			     obs_source_get_unversioned_id(source));
		}

		return true;
	};

	for (auto sourceType : local_context.requireSourceTypes) {
		switch (sourceType) {
		case OBS_SOURCE_TYPE_SCENE:
			obs_enum_scenes(process, &local_context);
			break;
		default:
			break;
		}
	}

	// Iterate over all sources
	obs_enum_sources(process, &local_context);

	// Response codec collection is our root object
	output->SetList(local_context.list);
}

//
// The nine shapes the host API asks for.
//
// Every OBS_SOURCE_* constant in the plug-in's API surface used to be
// written at the call site, which is what kept SEApiMessageHandler.cpp
// bound to libobs for 27 of its tokens. They live here now, one
// combination per function, and each handler body is a single call
// (CORE-757).
//

void SerializeAvailableInputSourceTypes(CefRefPtr<CefValue> &output)
{
	SerializeAvailableInputCatalog(output,
				       OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO);
}

void SerializeAvailableVideoInputSourceTypes(CefRefPtr<CefValue> &output)
{
	SerializeAvailableInputCatalog(output, OBS_SOURCE_VIDEO);
}

void SerializeAvailableAudioInputSourceTypes(CefRefPtr<CefValue> &output)
{
	SerializeAvailableInputCatalog(output, OBS_SOURCE_AUDIO);
}

void SerializeAvailableFilterSourceTypes(CefRefPtr<CefValue> &output)
{
	SerializeAvailableFilterCatalog(output,
					OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO);
}

void SerializeAvailableVideoFilterSourceTypes(CefRefPtr<CefValue> &output)
{
	SerializeAvailableFilterCatalog(output, OBS_SOURCE_VIDEO);
}

void SerializeAvailableAudioFilterSourceTypes(CefRefPtr<CefValue> &output)
{
	SerializeAvailableFilterCatalog(output, OBS_SOURCE_AUDIO);
}

void SerializeExistingInputSources(CefRefPtr<CefValue> &output)
{
	SerializeExistingSources(output,
				 OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO, 0L,
				 {OBS_SOURCE_TYPE_INPUT, OBS_SOURCE_TYPE_SCENE},
				 false);
}

void SerializeExistingVideoInputSources(CefRefPtr<CefValue> &output)
{
	SerializeExistingSources(output, OBS_SOURCE_VIDEO, 0L,
				 {OBS_SOURCE_TYPE_INPUT, OBS_SOURCE_TYPE_SCENE},
				 false);
}

void SerializeExistingAudioInputSources(CefRefPtr<CefValue> &output)
{
	SerializeExistingSources(output, OBS_SOURCE_AUDIO, 0L,
				 {OBS_SOURCE_TYPE_INPUT, OBS_SOURCE_TYPE_SCENE},
				 false);
}

void SerializeObsSourceProperties(CefRefPtr<CefValue> input,
				  CefRefPtr<CefValue> &output)
{
	output->SetNull();

	if (!input.get() || input->GetType() != VTYPE_DICTIONARY)
		return;

	auto d = input->GetDictionary();

	if (!d->HasKey("class") || d->GetType("class") != VTYPE_STRING)
		return;

	std::string id = d->GetString("class");

	OBSDataAutoRelease settings = SETRACE_SCOPEREF(obs_data_create());

	if (d->HasKey("settings")) {
		if (!DeserializeObsData(d->GetValue("settings"), settings))
			return;
	}

	OBSSourceAutoRelease source = SETRACE_SCOPEREF(
		obs_source_create_private(id.c_str(), id.c_str(), settings));

	if (!source)
		return;

	auto root = CefDictionaryValue::Create();

	SerializeObsSource(source, root, false, true);

	output->SetDictionary(root);
}

void SerializeLoadedObsModules(CefRefPtr<CefValue> &output)
{
	struct local_context {
		CefRefPtr<CefListValue> list = CefListValue::Create();
	};

	local_context context;

	obs_enum_modules(
		[](void *param, obs_module_t *module) -> void {
			auto context = static_cast<local_context *>(param);

			// auto libHandle = obs_get_module_lib(module);

			std::string file_name =
				safe_str(obs_get_module_file_name(module));

			std::string binary_path = safe_str(
				obs_get_module_binary_path(module), "");

			char *binaryAbsPath =
				os_get_abs_path_ptr(binary_path.c_str());
			binary_path = safe_str(binaryAbsPath, "");
			bfree(binaryAbsPath);

			std::string name =
				safe_str(obs_get_module_name(module), "");
			std::string author =
				safe_str(obs_get_module_author(module), "");
			std::string desc = safe_str(
				obs_get_module_description(module), "");

			auto item = CefDictionaryValue::Create();

			item->SetString("binaryFileName", file_name);
			item->SetString("name", name);
			item->SetString("binaryFilePath", binary_path);
			item->SetString("author", author);
			item->SetString("description", desc);

			context->list->SetDictionary(context->list->GetSize(),
						     item);
		},
		&context);

	output->SetList(context.list);
}
