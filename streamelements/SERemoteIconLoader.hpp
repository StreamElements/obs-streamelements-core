#pragma once

#include <QIcon>
#include <QPixmap>

#include <functional>
#include <memory>

class SERemoteIconLoader {
public:
	typedef std::function<void(const QIcon)> setIcon_callback_t;

public:
	// A non-null default pixmap must be supplied on the Qt UI thread.
	static std::shared_ptr<SERemoteIconLoader>
	Create(setIcon_callback_t setIcon, const char *url = nullptr,
	       QPixmap *defaultPixmap = nullptr,
	       bool requireQtPostTaskOnCached = true);

public:
	SERemoteIconLoader(setIcon_callback_t setIcon, const char *url,
			   QPixmap *defaultPixmap,
			   bool requireQtPostTaskOnCached);
	~SERemoteIconLoader();

	SERemoteIconLoader(const SERemoteIconLoader &) = delete;
	SERemoteIconLoader &operator=(const SERemoteIconLoader &) = delete;

	void LoadUrlInternal(const char *url, bool requireQtPostTaskOnCached);

public:
	void Cancel();
	void LoadUrl(const char *url);

private:
	struct State;
	const std::shared_ptr<State> m_state;
};
