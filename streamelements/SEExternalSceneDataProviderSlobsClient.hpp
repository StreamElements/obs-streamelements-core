#pragma once

#include "SEExternalSceneDataProvider.hpp"
#include <memory>
#include <string>

class SEExternalSceneDataProviderSlobsClient
	: public SEExternalSceneDataProvider {
public:
	SEExternalSceneDataProviderSlobsClient(
		std::string providerId,
		std::shared_ptr<SELocalFilesystemHttpServer> httpServer);

protected:
	virtual bool GetSceneCollections(
		std::vector<scene_collection_t>& result) override;

	virtual bool GetSceneCollection(
		std::string collectionId,
		scene_collection_content_t& result) override;

private:
	// UTF-8, as expected by libobs file APIs.
	std::string m_basePath;
};
