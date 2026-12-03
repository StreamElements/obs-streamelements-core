#include "SERemoteIconLoader.hpp"
#include "SEUtils/SEAsyncTaskUtils.hpp"
#include "SEUtils/SEHttpUtils.hpp"

#include <QApplication>
#include <QByteArray>
#include <QCache>
#include <QThread>

#include <cstdint>
#include <limits>
#include <mutex>
#include <string>
#include <utility>

// Only touched on the Qt UI thread, including cache hits (QCache updates its
// recency list even on lookup).
static QCache<QString, QIcon> s_cache;

struct SERemoteIconLoader::State {
	explicit State(setIcon_callback_t setIcon)
		: m_setIcon(std::move(setIcon))
	{
	}

	// Serialize delivery with Cancel(), including when a callback re-enters
	// Cancel() or LoadUrl(). No path waits for the worker or the Qt queue.
	std::recursive_mutex m_mutex;
	std::shared_ptr<CancelableTask> m_task;
	setIcon_callback_t m_setIcon;
	std::uint64_t m_generation = 0;

	// Caller holds m_mutex. CancelableTask::Cancel() only sets a flag.
	void Invalidate()
	{
		++m_generation;
		if (m_task) {
			m_task->Cancel();
			m_task.reset();
		}
	}

	template<typename Work>
	static auto ForRequest(std::weak_ptr<State> weakState,
			       std::uint64_t generation, Work work)
	{
		return [weakState, generation, work = std::move(work)]() {
			auto state = weakState.lock();
			if (!state)
				return;

			// Cancellation may have happened after the HTTP worker
			// checked its own task, or after a cache hit was queued.
			std::lock_guard guard(state->m_mutex);
			if (state->m_generation == generation)
				work(*state);
		};
	}

	void LoadOnUi(const std::weak_ptr<State> &weakState,
		      const std::string &url, bool deferCached)
	{
		const QString cacheKey = QString::fromStdString(url);
		const auto generation = m_generation;
		if (const auto *cached = s_cache.object(cacheKey)) {
			if (deferCached) {
				auto deliver = ForRequest(
					weakState, generation,
					[icon = *cached](State &state) {
						state.m_setIcon(icon);
					});
				QtPostTask(std::move(deliver));
			} else {
				m_setIcon(*cached);
			}
			return;
		}

		m_task = HttpGetAsync(url, [weakState, generation,
					    cacheKey](bool success, void *data,
						      size_t len) {
			if (!success || !data || len == 0 ||
			    len > static_cast<size_t>((std::numeric_limits<
						       qsizetype>::max)()) ||
			    weakState.expired())
				return;

			// The HTTP buffer is valid only for this callback.
			QByteArray bytes(static_cast<const char *>(data),
					 static_cast<qsizetype>(len));
			// Pixmap construction and decoding must run on Qt's
			// UI thread, not the HTTP worker (SELIVE-2TW).
			QtPostTask(ForRequest(
				weakState, generation,
				[cacheKey,
				 bytes = std::move(bytes)](State &state) {
					QPixmap pixmap;
					if (!pixmap.loadFromData(bytes))
						return;

					const QIcon icon(pixmap);
					s_cache.insert(cacheKey,
						       new QIcon(icon));
					state.m_setIcon(icon);
				}));
		});
	}
};

SERemoteIconLoader::SERemoteIconLoader(setIcon_callback_t setIcon,
				       const char *url, QPixmap *defaultPixmap,
				       bool requireQtPostTaskOnCached)
	: m_state(std::make_shared<State>(std::move(setIcon)))
{
	if (url && *url) {
		LoadUrlInternal(url, requireQtPostTaskOnCached);
	} else if (defaultPixmap) {
		// The caller owns this pixmap; take the icon on the UI thread
		// now rather than posting a task with the borrowed pointer.
		const bool onUi = qApp &&
				  QThread::currentThread() == qApp->thread();
		Q_ASSERT(onUi);
		if (!onUi)
			return;

		auto deliver = State::ForRequest(
			m_state, 0,
			[icon = QIcon(*defaultPixmap)](State &state) {
				state.m_setIcon(icon);
			});
		if (requireQtPostTaskOnCached)
			QtPostTask(std::move(deliver));
		else
			deliver();
	}
}

SERemoteIconLoader::~SERemoteIconLoader()
{
	Cancel();
}

std::shared_ptr<SERemoteIconLoader>
SERemoteIconLoader::Create(setIcon_callback_t setIcon, const char *url,
			   QPixmap *defaultPixmap,
			   bool requireQtPostTaskOnCached)
{
	return std::make_shared<SERemoteIconLoader>(std::move(setIcon), url,
						    defaultPixmap,
						    requireQtPostTaskOnCached);
}

void SERemoteIconLoader::Cancel()
{
	std::lock_guard guard(m_state->m_mutex);
	m_state->Invalidate();
}

void SERemoteIconLoader::LoadUrl(const char *url)
{
	LoadUrlInternal(url, true);
}

void SERemoteIconLoader::LoadUrlInternal(const char *url,
					 bool requireQtPostTaskOnCached)
{
	if (!url || !qApp)
		return;

	std::uint64_t generation;
	{
		std::lock_guard guard(m_state->m_mutex);
		m_state->Invalidate();
		generation = m_state->m_generation;
	}

	const bool onUi = QThread::currentThread() == qApp->thread();
	const std::weak_ptr<State> weakState = m_state;
	auto load = State::ForRequest(
		weakState, generation,
		[weakState, url = std::string(url),
		 deferCached = onUi &&
			       requireQtPostTaskOnCached](State &state) {
			state.LoadOnUi(weakState, url, deferCached);
		});
	if (onUi)
		load();
	else
		QtPostTask(std::move(load));
}
