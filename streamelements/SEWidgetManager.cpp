#include "SEWidgetManager.hpp"

#include "SEStatePersistence.hpp"
#include "SEHostEventDispatcher.hpp"
#include "ISEMenuManager.hpp"
#include "SEUtils.hpp"
#include "SEMain.hpp"

#include <cassert>
#include <mutex>

#include <QApplication>

SEWidgetManager::SEWidgetManager(QMainWindow *parent,
				 std::shared_ptr<SEApiServices> apiServices)
	: m_parent(parent),
	  m_nativeCentralWidget(nullptr),
	  m_apiServices(apiServices)
{
	assert(parent);
}

//
// Destroying a dock widget while OBSInit() is still on the stack corrupts the
// widget tree: OBS can emit FINISHED_LOADING and EXIT from two separate
// on_event() calls inside OBSBasic::OnFirstLoad() without ever returning to
// its own event loop, so our widgets get built into a main window that is
// already being dismantled and then torn down seconds later. The fault landed
// in QWidget::~QWidget reading a child's d->parent, which pointed at neither
// the dock nor anything live (CORE-786).
//
// So: only delete when OBS has demonstrably reached its own event loop.
// Otherwise detach the dock from OBS's tree and leak it. This path is reached
// during shutdown of a process that is exiting anyway, and a handful of leaked
// docks is a straight trade against a crash. IsObsInitFinished() is true for
// the entire normal lifetime of the plugin, so RemoveDockWidget() at runtime
// still deletes and nothing accumulates.
//
SEWidgetManager::~SEWidgetManager()
{
	// FIRST, before anything below hides or removes a dock.
	//
	// Both of those emit synchronously, and this is the BASE destructor:
	// the derived part is gone and the vtable is demoted to one where
	// SerializeDockingWidgets() is pure virtual. A handler that ran here
	// would schedule exactly that call (SELIVE-215).
	*m_alive = false;

	while (DestroyCurrentCentralWidget()) {
		// NOP
	}

	for (auto pair : m_dockWidgets) {
		blog(LOG_INFO,
		     "[obs-streamelements-core]: destroying dock widget '%s'",
		     pair.first.c_str());

		// pair.second is already a QPointer (see the header), so a dock
		// destroyed behind our back -- by its QMainWindow parent during
		// OBS teardown, or by a deleteLater() posted elsewhere -- reads
		// back null here rather than dangling.
		//
		// Wrapping the raw pointer in a QPointer *here* would not work
		// and was the gap in the first version of this fix: QPointer
		// only tracks destructions that happen after it is constructed,
		// so one built from an already-dangling pointer is born
		// non-null and the guard passes (CORE-786).
		QPointer<QDockWidget> dock = pair.second;

		if (!dock) {
			blog(LOG_INFO,
			     "[obs-streamelements-core]: dock widget '%s' was already destroyed; skipping",
			     pair.first.c_str());
			continue;
		}

		// Sever this dock's signals before touching it. m_alive above
		// already makes the handlers no-ops; this stops them being
		// entered at all, and a dock on its way out has nothing worth
		// reporting.
		QObject::disconnect(dock, nullptr, nullptr, nullptr);

		if (m_parent)
			m_parent->removeDockWidget(dock);

		// Deliberately NOT draining the event queue here (CORE-777).
		// A QApplication::sendPostedEvents() at this point dispatches
		// any DeferredDelete already posted for this very widget,
		// destroying it, and the delete below then runs on an
		// already-destructed object. That aborts inside Qt, where
		// ~QObject deletes its QObjectData through a pure virtual
		// destructor: the second pass finds the vtable degraded to
		// QObjectData and lands in _purecall.
		//
		// Draining buys nothing anyway -- ~QObject discards the events
		// posted to the object being destroyed.

		if (!dock)
			continue;

		SEDeleteDockWidgetWhenSafe(dock, pair.first.c_str(), false);
	}

	m_dockWidgets.clear();
	m_dockWidgetAreas.clear();
}

//
// The QApplication::sendPostedEvents() and setMinimumSize() black
// magic below is a very unpleasant hack to ensure that the central
// widget remains the same size as the previously visible central
// widget.
//
// This is done by first measuring the size() of the current
// central widget, then removing the current central widget and
// replacing it with a new one, setting the new widget MINIMUM
// size to the previously visible central widget width & height
// and draining the Qt message queue with a call to
// QApplication::sendPostedEvents().
// Then we reset the new central widget minimum size to 0x0.
//
void SEWidgetManager::PushCentralWidget(
	QWidget *widget)
{
	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	//if (m_currentCentralWidget) return;
	if (m_nativeCentralWidget) return;

	// This will be additionally enforced by
	// OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED event handler in
	// handle_obs_frontend_event defined in SEMain.cpp
	//obs_frontend_set_preview_program_mode(false);

	// Make sure changes take effect by draining the event queue
	SEDrainEventQueue();

	QSize prevSize = mainWindow()->centralWidget()->size();

	widget->setMinimumSize(prevSize);

	m_nativeCentralWidget = m_parent->takeCentralWidget();

	m_parent->setCentralWidget(widget);

	// Drain event queue
	SEDrainEventQueue();

	widget->setMinimumSize(0, 0);

	/*
	QLayout* layout = m_parent->centralWidget()->findChild<QLayout*>("previewLayout");
	QWidget* preview = m_parent->centralWidget()->findChild<QWidget*>("preview");

	preview->setVisible(false);
	layout->addWidget(widget);

	m_currentCentralWidget = widget;
	*/
}

bool SEWidgetManager::DestroyCurrentCentralWidget()
{
	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	//if (!m_currentCentralWidget) return false;
	if (!m_nativeCentralWidget) return false;

	/*
	QLayout* layout = m_parent->centralWidget()->findChild<QLayout*>("previewLayout");
	QWidget* preview = m_parent->centralWidget()->findChild<QWidget*>("preview");

	m_currentCentralWidget->setVisible(false);

	m_currentCentralWidget->parentWidget()->layout()->removeWidget(m_currentCentralWidget);
	m_currentCentralWidget->deleteLater();

	preview->setVisible(true);

	m_currentCentralWidget = nullptr;
	*/

	SaveDockWidgetsGeometry();

	auto currentCentralWisget = m_parent->centralWidget();
	if (currentCentralWisget != m_nativeCentralWidget) {
		static_cast<SEBrowserWidget *>(currentCentralWisget)
			->RemoveVideoCompositionView();
	}

	SEDrainEventQueue();
	QSize currSize = mainWindow()->centralWidget()->size();

	m_parent->setCentralWidget(m_nativeCentralWidget);

	m_nativeCentralWidget = nullptr;

	mainWindow()->centralWidget()->setMinimumSize(currSize);

	// Drain event queue
	SEDrainEventQueue();

	mainWindow()->centralWidget()->setMinimumSize(0, 0);

	RestoreDockWidgetsGeometry();

	// No more widgets
	return false;
}

bool SEWidgetManager::HasCentralWidget()
{
	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	//return !!m_currentCentralWidget;
	return !!m_nativeCentralWidget;
}

void SEWidgetManager::OnObsExit()
{
	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	// Empty stack
	while (DestroyCurrentCentralWidget()) {
	}
}

bool SEWidgetManager::AddDockWidget(
	const char *const id, const char *const title, QWidget *const widget,
	const Qt::DockWidgetArea area, const Qt::DockWidgetAreas allowedAreas,
	const QDockWidget::DockWidgetFeatures features)
{
	assert(id);
	assert(title);
	assert(widget);

	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	if (m_dockWidgets.count(id)) {
		return false;
	}

	class TrackedDockWidget : public QDockWidget {
	public:
		TrackedDockWidget(
			std::shared_ptr<ISEHostEventDispatcher> dispatcher,
			const QString &title, QWidget *parent = Q_NULLPTR,
			Qt::WindowFlags flags = Qt::WindowFlags())
			: QDockWidget(title, parent, flags),
			  m_hostEventDispatcher(dispatcher)
		{
			setAttribute(Qt::WA_NativeWindow);
		}

	private:
		//
		// Held, not fetched: a local class has no enclosing object to
		// reach through, and a dock outlives any particular call. Not
		// a ring -- nothing the dispatcher holds owns a dock.
		//
		std::shared_ptr<ISEHostEventDispatcher> m_hostEventDispatcher;

	protected:
		virtual void resizeEvent(QResizeEvent *event) override
		{
			QDockWidget::resizeEvent(event);

			if (m_hostEventDispatcher) {
				m_hostEventDispatcher
					->AdviseHostUserInterfaceStateChanged();
			}
		}

		virtual void moveEvent(QMoveEvent *event) override
		{
			QDockWidget::moveEvent(event);

			if (m_hostEventDispatcher) {
				m_hostEventDispatcher
					->AdviseHostUserInterfaceStateChanged();
			}
		}

		virtual void closeEvent(QCloseEvent *event) override
		{
			event->ignore();

			setVisible(false);
		}

		virtual bool event(QEvent* event) override
		{
			if (event->type() == QEvent::NonClientAreaMouseButtonDblClick) {
				event->ignore();

				setFloating(!isFloating());

				return true;
			}

			return QDockWidget::event(event);
		}
	};

	auto services = ApiServices();

	QDockWidget *dock = new TrackedDockWidget(
		services ? services->hostEventDispatcher : nullptr, title,
		m_parent);

	dock->setObjectName(QString(id));

	dock->setAllowedAreas(allowedAreas);
	dock->setFeatures(features);
	dock->setWindowTitle(title);

#ifdef _WIN32
	// OBS can enter a nested event loop to load Twitch channel info
	// just after restoring our docks. Do not have the restored windows
	// compete for foreground focus while their native browser children
	// are coming up. Mouse clicks and explicit focus still work.
	const bool activateDock = SEIsEventPumpAllowed();
	if (!activateDock)
		dock->setAttribute(Qt::WA_ShowWithoutActivating);
#else
	const bool activateDock = true;
#endif

	dock->setWidget(widget);

	//
	// Qt::NoDockWidgetArea is not a valid argument to addDockWidget()
	// (CORE-967).
	//
	// checkDockWidgetArea() accepts only Left/Right/Top/Bottom; anything
	// else is rejected with "QMainWindow::addDockWidget: invalid 'area'
	// argument" and the function returns having done nothing. The dock is
	// then never registered in QMainWindowLayout -- and every OBS log on a
	// machine running this carries four of those warnings per start.
	//
	// What followed made it worse. setFloating(false) on a dock the layout
	// has never heard of, whose parent is nonetheless the main window, docks
	// it through a path that skipped addDockWidget's bookkeeping; and the
	// event-queue drains between the two setFloating() calls dispatched
	// arbitrary posted events -- DeferredDelete included -- in the middle of
	// manipulating dock layout. CORE-786 established what pumping there
	// costs.
	//
	// The result is a QMainWindowLayout holding a half-registered dock, and
	// that structure is exactly what QMainWindow::restoreState() walks on
	// the next scene-collection change. SELIVE-1Z faults there, in
	// QLayout::totalMinimumSize, on a pure virtual.
	//
	// A floating dock is made by adding it to a real area and then floating
	// it, which is the documented sequence. The requested area is still
	// recorded as-asked, so GetDockWidgetArea() and its "floating" spelling
	// are unchanged.
	//
	const Qt::DockWidgetArea placementArea =
		area == Qt::NoDockWidgetArea ? Qt::RightDockWidgetArea : area;

	m_parent->addDockWidget(placementArea, dock);

	m_dockWidgets[id] = dock;
	m_dockWidgetAreas[id] = area;

	if (area == Qt::NoDockWidgetArea)
		dock->setFloating(true);

	std::string savedId = id;

	// Both handlers below outlive this manager by construction: the
	// connection belongs to the dock. See m_alive.
	std::weak_ptr<bool> alive = m_alive;

	QObject::connect(
		dock, &QDockWidget::dockLocationChanged,
		[savedId, dock, this, alive](Qt::DockWidgetArea area) {
			auto live = alive.lock();

			if (!live || !*live)
				return;

			std::lock_guard<std::recursive_mutex> guard(m_mutex);

			if (!m_dockWidgets.count(savedId)) {
				return;
			}

			m_dockWidgetAreas[savedId] = area;

			QtPostTask([statePersistence =
					    m_statePersistence]() -> void {
				auto persistence = statePersistence.lock();

				if (!persistence)
					return;

				persistence->PersistState();
			});
		});

	QObject::connect(dock, &QDockWidget::visibilityChanged, [this, alive]() {
		auto live = alive.lock();

		if (!live || !*live)
			return;

		QtPostTask([statePersistence = m_statePersistence]() -> void {
			auto persistence = statePersistence.lock();

			if (!persistence)
				return;

			persistence->PersistState();
		});

		//
		// Captured, not fetched. This asked the singleton whether the
		// plugin was still alive because it had no hold on what it
		// wanted; now it takes the menu manager itself, weakly, so a
		// task that lands after teardown finds an expired pointer
		// instead of interrogating global state.
		//
		std::weak_ptr<ISEMenuManager> menuManager;

		if (auto apiServices = ApiServices()) {
			menuManager = apiServices->menuManager;
		}

		QtDelayTask(
			[menuManager]() -> void {
				auto menu = menuManager.lock();

				if (!menu)
					return;

				menu->Update();
			},
			1);
	});

	// Bring docks opened at runtime to the front.
	if (activateDock) {
		dock->raise();
		dock->activateWindow();
		dock->raise();
	}

	return true;
}

bool SEWidgetManager::ShowWidgetById(const char *const id)
{
	assert(id);

	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	if (!m_dockWidgets.count(id)) {
		return false;
	}

	QDockWidget *dock = m_dockWidgets[id];

	// Null when Qt destroyed the dock behind our back (CORE-786).
	if (!dock)
		return false;

	dock->setVisible(true);

	return true;
}

bool SEWidgetManager::SetWidgetTitleById(const char* const id,
	const char* const title)
{
	assert(id);

	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	if (!m_dockWidgets.count(id)) {
		return false;
	}

	QDockWidget *dock = m_dockWidgets[id];

	// Null when Qt destroyed the dock behind our back (CORE-786).
	if (!dock)
		return false;

	dock->setWindowTitle(QString(title));

	return true;
}

bool SEWidgetManager::HideWidgetById(const char *const id)
{
	assert(id);

	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	if (!m_dockWidgets.count(id)) {
		return false;
	}

	QDockWidget *dock = m_dockWidgets[id];

	// Null when Qt destroyed the dock behind our back (CORE-786).
	if (!dock)
		return false;

	dock->setVisible(false);

	return true;
}

static QDockWidget *GetSystemWidgetById(const char *widgetId)
{
	QMainWindow *main = (QMainWindow *)obs_frontend_get_main_window();

	if (!main)
		return nullptr;

	auto list = main->findChildren<QDockWidget *>();

	for (auto item : list) {
		auto name = QString(":") + item->objectName();

		if (name == widgetId)
			return item;
	}

	return nullptr;
}

bool SEWidgetManager::ToggleWidgetFloatingStateById(
	const char *const id)
{
	assert(id);

	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	QDockWidget *dock = nullptr;

	if (m_dockWidgets.count(id)) {
		dock = m_dockWidgets[id];
	} else {
		dock = GetSystemWidgetById(id);
	}

	if (!dock)
		return false;

	dock->setFloating(!dock->isFloating());

	return true;
}

bool SEWidgetManager::SetWidgetDimensionsById(const char *const id,
							  const int width,
							  const int height)
{
	assert(id);

	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	if (!m_dockWidgets.count(id)) {
		return false;
	}

	QDockWidget *dock = m_dockWidgets[id];

	// Null when Qt destroyed the dock behind our back (CORE-786).
	if (!dock)
		return false;

	if (!dock->isFloating() || !dock->window()) {
		return false;
	}

	SEDrainEventQueue();

	QSize prevMin = dock->window()->minimumSize();
	QSize prevMax = dock->window()->maximumSize();

	if (width >= 0) {
		dock->window()->setMinimumWidth(width);
		dock->window()->setMaximumWidth(width);
	}

	if (height >= 0) {
		dock->window()->setMinimumHeight(height);
		dock->window()->setMaximumHeight(height);
	}

	SEDrainEventQueue();

	dock->window()->setMinimumSize(prevMin);
	dock->window()->setMaximumSize(prevMax);

	return true;
}

bool SEWidgetManager::SetWidgetPositionById(const char *const id,
							const int left,
							const int top)
{
	assert(id);

	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	QDockWidget *dock = nullptr;

	if (m_dockWidgets.count(id)) {
		dock = m_dockWidgets[id];
	} else {
		dock = GetSystemWidgetById(id);
	}

	if (!dock)
		return false;

	QPoint pos = dock->window()->pos();

	if (left >= 0) {
		pos.setX(left);
	}

	if (top >= 0) {
		pos.setY(top);
	}

	dock->window()->move(pos);

	return true;
}

bool SEWidgetManager::RemoveDockWidget(const char *const id)
{
	assert(id);

	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	if (!m_dockWidgets.count(id)) {
		return false;
	}

	QPointer<QDockWidget> dock = m_dockWidgets[id];

	m_dockWidgets.erase(id);
	m_dockWidgetAreas.erase(id);

	// The map entry goes either way; the widget is only touched if Qt has
	// not already destroyed it (CORE-786).
	if (!dock)
		return true;

	if (m_parent)
		m_parent->removeDockWidget(dock);

	SEDeleteDockWidgetWhenSafe(dock, id, true);

	return true;
}

void SEWidgetManager::GetDockWidgetIdentifiers(
	std::vector<std::string> &result)
{
	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	for (auto imap : m_dockWidgets) {
		result.push_back(imap.first);
	}
}

bool SEWidgetManager::HasDockWidget(const char *const id)
{
	assert(id);

	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	return m_dockWidgets.count(id) > 0;
}

QDockWidget *SEWidgetManager::GetDockWidget(const char *const id)
{
	assert(id);

	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	if (!m_dockWidgets.count(id)) {
		return nullptr;
	}

	return m_dockWidgets[id];
}

SEWidgetManager::DockWidgetInfo *
SEWidgetManager::GetDockWidgetInfo(const char *const id)
{
	assert(id);

	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	QDockWidget *dockWidget = GetDockWidget(id);

	if (!dockWidget) {
		return nullptr;
	}

	SEWidgetManager::DockWidgetInfo *result =
		new SEWidgetManager::DockWidgetInfo();

	result->m_widget = dockWidget->widget();

	result->m_id = id;
	result->m_title = dockWidget->windowTitle().toStdString();
	result->m_visible = dockWidget->isVisible();

	if (dockWidget->isFloating()) {
		result->m_dockingArea = "floating";
	} else {
		switch (m_dockWidgetAreas[id]) {
		case Qt::LeftDockWidgetArea:
			result->m_dockingArea = "left";
			break;
		case Qt::RightDockWidgetArea:
			result->m_dockingArea = "right";
			break;
		case Qt::TopDockWidgetArea:
			result->m_dockingArea = "top";
			break;
		case Qt::BottomDockWidgetArea:
			result->m_dockingArea = "bottom";
			break;
		//case Qt::NoDockWidgetArea:
		default:
			result->m_dockingArea = "floating";
			break;
		}
	}

	return result;
}

void SEWidgetManager::SerializeDockingWidgets(std::string &output)
{
	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	CefRefPtr<CefValue> root = CefValue::Create();

	SerializeDockingWidgets(root);

	// Convert data to JSON
	CefString jsonString = CefWriteJSON(root, JSON_WRITER_DEFAULT);

	output = jsonString.ToString();
}

void SEWidgetManager::DeserializeDockingWidgets(std::string &input)
{
	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	// Convert JSON string to CefValue
	CefRefPtr<CefValue> root = CefParseJSON(
		CefString(input), JSON_PARSER_ALLOW_TRAILING_COMMAS);

	// Null for unparsable input, and the overload below dereferences it
	// without checking. Same defect as CORE-1601, one call frame further on.
	if (!root.get())
		return;

	DeserializeDockingWidgets(root);
}

void SEWidgetManager::SaveDockWidgetsGeometry()
{
	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	m_dockWidgetSavedMinSize.clear();

	SEDrainEventQueue();

	for (auto iter : m_dockWidgets) {
		// Null when Qt destroyed the dock behind our back (CORE-786).
		if (!iter.second)
			continue;

		m_dockWidgetSavedMinSize[iter.first] = iter.second->size();
	}
}

void SEWidgetManager::RestoreDockWidgetsGeometry()
{
	std::lock_guard<std::recursive_mutex> guard(m_mutex);

	SEDrainEventQueue();

	std::map<std::string, QSize> maxSize;

	for (auto iter : m_dockWidgetSavedMinSize) {
		QPointer<QDockWidget> dock;

		if (m_dockWidgets.count(iter.first))
			dock = m_dockWidgets[iter.first];

		if (dock) {
			maxSize[iter.first] = dock->maximumSize();

			dock->setMinimumSize(iter.second);
			dock->setMaximumSize(iter.second);
		}
	}

	SEDrainEventQueue();

	for (auto iter : m_dockWidgetSavedMinSize) {
		QPointer<QDockWidget> dock;

		if (m_dockWidgets.count(iter.first))
			dock = m_dockWidgets[iter.first];

		if (dock) {
			dock->setMinimumSize(QSize(0, 0));
			dock->setMaximumSize(maxSize[iter.first]);
		}
	}

	SEDrainEventQueue();
}
