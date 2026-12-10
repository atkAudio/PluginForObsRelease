#include "PluginHost.h"
#include "../PluginHost2/PluginGraph.h"
#include "Core/HostAudioProcessor.h"
#include "UI/HostEditorWindow.h"
#include <atkaudio/AudioProcessorGraphMT/RealtimeThreadPool.h>
#include <atkaudio/FifoBuffer.h>
#include <atkaudio/Logging.h>
#include <chrono>
#include <memory>

#include "UI/DockOnTop.h"
#include "UI/QtDockWidget.h"
#include <atkaudio/GlobalSettings.h>
#include <obs-frontend-api.h>
#include <obs-module.h>
#include <QtCore>
#include <QtWidgets>

struct atk::PluginHost::Impl : public juce::AsyncUpdater
{
    enum
    {
        STATE_WAIT_TIMEOUT_MS = 3000
    };

    enum UpdateFlags
    {
        None = 0,
        PrepareProcessor = 1 << 0,
        RestoreState = 1 << 1,
        SidechainSelection = 1 << 2
    };

    std::atomic<int> pendingUpdateFlags{UpdateFlags::None};
    std::atomic<int> pendingChannels{0};
    std::atomic<int> pendingSamples{0};
    std::atomic<double> pendingSampleRate{0.0};
    std::atomic<bool> pendingSidechainSelected{false};
    std::string pendingStateString;
    juce::CriticalSection pendingStateLock;

    bool wasUsingThreading = false;

    struct ProcessJobContext
    {
        Impl* owner = nullptr;
        std::atomic<bool> completed{true}; // Start as completed (no pending job)
        std::mutex mutex;
        std::condition_variable cv;

        void reset()
        {
            completed.store(false, std::memory_order_release);
        }

        void markCompleted()
        {
            std::lock_guard<std::mutex> lock(mutex);
            completed.store(true, std::memory_order_release);
            cv.notify_all();
        }

        void waitForCompletion()
        {
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait(lock, [this] { return completed.load(std::memory_order_acquire); });
        }

        bool waitForCompletionWithTimeout(std::chrono::milliseconds timeout)
        {
            std::unique_lock<std::mutex> lock(mutex);
            return cv.wait_for(lock, timeout, [this] { return completed.load(std::memory_order_acquire); });
        }

        bool isCompleted() const
        {
            return completed.load(std::memory_order_acquire);
        }
    };

    static void executeProcessJob(void* userData)
    {
        auto* context = static_cast<ProcessJobContext*>(userData);
        if (!context || !context->owner)
        {
            if (context)
                context->markCompleted();
            return;
        }

        auto* impl = context->owner;

        if (!impl->processorLock.tryEnter())
        {
            context->markCompleted();
            return;
        }

        auto* processor = impl->hostProcessor.get();
        if (processor == nullptr)
        {
            impl->processorLock.exit();
            context->markCompleted();
            return;
        }

        if (!processor->getCallbackLock().tryEnter())
        {
            impl->processorLock.exit();
            context->markCompleted();
            return;
        }

        const int maxBlockSize = impl->numSamples;
        if (maxBlockSize <= 0)
        {
            processor->getCallbackLock().exit();
            impl->processorLock.exit();
            context->markCompleted();
            return;
        }

        const int numChannels = impl->workerBuffer.getNumChannels();
        auto& workBuffer = impl->workerBuffer;
        auto& workMidi = impl->workerMidiBuffer;

        for (int available = impl->inputFifo.getNumReady(); available > 0; available -= maxBlockSize)
        {
            const int toProcess = juce::jmin(available, maxBlockSize);

            workBuffer.setSize(numChannels, toProcess, false, false, true);

            for (int ch = 0; ch < numChannels; ++ch)
                impl->inputFifo.read(workBuffer.getWritePointer(ch), ch, toProcess, ch == numChannels - 1);

            workMidi.clear();

            if (!processor->isSuspended())
            {
                juce::AudioProcessLoadMeasurer::ScopedTimer timer(impl->loadMeasurer, toProcess);
                processor->processBlock(workBuffer, workMidi);
            }

            for (int ch = 0; ch < numChannels; ++ch)
                impl->outputFifo.write(workBuffer.getReadPointer(ch), ch, toProcess, ch == numChannels - 1);
        }

        processor->getCallbackLock().exit();
        impl->processorLock.exit();

        context->markCompleted();
    }

    static void frontendEventCallback(enum obs_frontend_event event, void* private_data)
    {
        auto* impl = static_cast<Impl*>(private_data);
        if (event == OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN)
            impl->obsExiting = true;
    }

    Impl()
        : hostProcessor(std::make_unique<HostAudioProcessor>())
        , mainComponent(new HostEditorComponent(hostProcessor.get()))
    {
        jobContext.owner = this;

        if (auto* hostProc = hostProcessor.get())
        {
            hostProc->getMultiCoreEnabled = [this]()
            {
                return useThreadPool.load(std::memory_order_acquire);
            };
            hostProc->setMultiCoreEnabled = [this](bool enabled)
            {
                setMultiCoreEnabled(enabled);
            };
            hostProc->getCpuLoad = [this]()
            {
                return getCpuLoad();
            };
            hostProc->getLatencyMs = [this]()
            {
                return getLatencyMs();
            };
        }

        obs_frontend_add_event_callback(frontendEventCallback, this);

        qtWidget = new atk::JuceQtWidget(
            mainComponent,
            [this]()
            {
                mainComponent->recreateUI();
                updateDockState();
            },
            [this]()
            {
                mainComponent->destroyUI();
                updateDockState();
            }
        );
        qtWidget->setWindowTitle("atkAudio PluginHost");
        qtWidget->setConstrainerGetter(
            [this]()
            {
                if (!mainComponent)
                    return (juce::ComponentBoundsConstrainer*)nullptr;
                return mainComponent->getEditorConstrainer();
            }
        );

        mainComponent->setIsDockedCallback(
            [this]()
            {
                if (!qtWidget)
                    return false;
                return qtWidget->isDocked();
            }
        );
        qtWidget->setDockStateChangedCallback(
            [this](bool isDocked)
            {
                if (!mainComponent)
                    return;
                mainComponent->setFooterVisible(!isDocked);
                updateDockState();
            }
        );

        mainComponent->destroyUI();
        mainComponent->setVisible(false);
    }

    ~Impl()
    {
        shuttingDown.store(true, std::memory_order_release);

        disconnectDockSignals();

        obs_frontend_remove_event_callback(frontendEventCallback, this);

        cancelPendingUpdate();

        std::lock_guard<std::mutex> lock(timerMutex);

        if (auto* hostProc = hostProcessor.get())
        {
            hostProc->getMultiCoreEnabled = nullptr;
            hostProc->setMultiCoreEnabled = nullptr;
            hostProc->getCpuLoad = nullptr;
            hostProc->getLatencyMs = nullptr;
        }

        jobContext.waitForCompletion();

        if (mainComponent)
            mainComponent->detachProcessor();

        {
            juce::ScopedLock lock(processorLock);

            if (auto* hostProc = hostProcessor.get())
            {
                hostProc->suspendProcessing(true);
                hostProc->clearPlugin();
            }

            hostProcessor.reset();
        }

        if (qtWidget)
            qtWidget->clearCallbacks();

        if (dockId)
        {
            // obs_frontend_remove_dock() destroys Qt widgets - defer to Qt event loop
            // Capture string by value since dockIdStorage will be destroyed
            std::string dockIdCopy = dockIdStorage;
            QMetaObject::invokeMethod(
                QCoreApplication::instance(),
                [dockIdCopy]() { obs_frontend_remove_dock(dockIdCopy.c_str()); },
                Qt::QueuedConnection
            );

            dockId = nullptr;
            qtWidget = nullptr; // ownership transferred to Qt dock
        }
        else if (qtWidget)
        {
            // Never docked - Qt has no ownership, and the widget was never parented or added to
            // a Qt dock, so there are no pending Qt events for it. Delete directly: ~Impl() runs
            // on the JUCE message thread (via destroyOnMessageThread), which is also the Qt main
            // thread, so direct deletion is safe. Avoid deleteLater() here - it would defer past
            // shutdownJuce_GUI() and cause JuceQtWidget::~JuceQtWidget() to re-create Desktop.
            delete qtWidget;
            qtWidget = nullptr;
        }

        mainComponent = nullptr; // owned by qtWidget (already deleted above or by Qt dock)
    }

    void handleAsyncUpdate() override
    {
        auto flags = pendingUpdateFlags.exchange(UpdateFlags::None);

        // Before RestoreState, so a plugin loaded by the restore gets the right sidechain layout
        // straight away instead of a second prepare.
        if (flags & UpdateFlags::SidechainSelection)
        {
            if (auto* processor = hostProcessor.get())
                processor->setObsSidechainSelected(pendingSidechainSelected.load());
        }

        if (flags & UpdateFlags::PrepareProcessor)
        {
            int channels = pendingChannels.load();
            int samples = pendingSamples.load();
            double rate = pendingSampleRate.load();
            prepareProcessorOnMessageThread(channels, samples, rate);
        }

        if (flags & UpdateFlags::RestoreState)
        {
            std::string stateString;
            {
                juce::ScopedLock lock(pendingStateLock);
                stateString = std::move(pendingStateString);
            }
            restoreStateOnMessageThread(stateString);
        }
    }

    void setSidechainSelected(bool selected)
    {
        pendingSidechainSelected.store(selected);
        pendingUpdateFlags.fetch_or(UpdateFlags::SidechainSelection);
        triggerAsyncUpdate();
    }

    void prepareProcessorOnMessageThread(int channels, int samples, double rate)
    {
        // Wait for any background processing job to complete first
        jobContext.waitForCompletion();

        // Acquire locks - audio callback uses tryEnter so it will bail out
        juce::ScopedLock lock(processorLock);
        auto* processor = hostProcessor.get();
        if (processor == nullptr)
            return;

        juce::ScopedLock callbackLock(processor->getCallbackLock());

        if (isPrepared)
            processor->releaseResources();

        auto layout = juce::AudioProcessor::BusesLayout();
        layout.inputBuses.add(juce::AudioChannelSet::canonicalChannelSet(channels));
        layout.outputBuses.add(juce::AudioChannelSet::canonicalChannelSet(channels));
        layout.inputBuses.add(juce::AudioChannelSet::canonicalChannelSet(channels));

        if (processor->checkBusesLayoutSupported(layout))
        {
            processor->setBusesLayout(layout);
            processor->setRateAndBufferSizeDetails(rate, samples);
            processor->prepareToPlay(rate, samples);
            if (auto* pool = atk::RealtimeThreadPool::getInstance())
            {
                if (!pool->isReady())
                    pool->initialize();
                pool->configureAudioProcessing(rate, samples);
            }

            loadMeasurer.reset(rate, samples);

            enum
            {
                BUFFERED_BLOCKS = 8
            };

            const int fifoSize = samples * BUFFERED_BLOCKS;
            inputFifo.setSize(channels * 2, fifoSize);
            outputFifo.setSize(channels * 2, fifoSize);
            workerBuffer.setSize(channels * 2, samples);
            workerMidiBuffer.ensureSize(fifoSize);

            isPrepared = true;
        }
    }

    void prepare(int newNumChannels, int maxNumSamples, double newSampleRate)
    {
        numChannels = newNumChannels;
        numSamples = juce::jmax(numSamples, maxNumSamples);
        sampleRate = newSampleRate;

        syncBuffer.setSize(newNumChannels * 2, numSamples, false, false, true);
        syncMidiBuffer.ensureSize(numSamples);

        pendingChannels.store(newNumChannels);
        pendingSamples.store(numSamples);
        pendingSampleRate.store(newSampleRate);
        pendingUpdateFlags.fetch_or(UpdateFlags::PrepareProcessor);
        triggerAsyncUpdate();
    }

    void process(float** buffer, int newNumChannels, int newNumSamples, double newSampleRate)
    {
        if (!buffer)
            return;

        bool needsReconfiguration =
            !isPrepared || numChannels != newNumChannels || numSamples < newNumSamples || sampleRate != newSampleRate;

        if (needsReconfiguration)
        {
            prepare(newNumChannels, newNumSamples, newSampleRate);
            return;
        }

        if (!isPrepared)
            return;

        auto* pool = atk::RealtimeThreadPool::getInstance();
        const bool canUseThreading = useThreadPool.load(std::memory_order_acquire) && pool && pool->isReady();

        if (canUseThreading)
        {
            if (!wasUsingThreading)
            {
                inputFifo.reset();
                outputFifo.reset();
                workerBuffer.clear();
                workerMidiBuffer.clear();
                wasUsingThreading = true;
            }

            jassert(newNumSamples <= numSamples);

            const int totalChannels = newNumChannels * 2;

            for (int ch = 0; ch < totalChannels; ++ch)
                inputFifo.write(buffer[ch], ch, newNumSamples, ch == totalChannels - 1);

            const int toRead = juce::jmin(outputFifo.getNumReady(), newNumSamples);

            for (int ch = 0; ch < totalChannels; ++ch)
            {
                if (toRead > 0)
                    outputFifo.read(buffer[ch], ch, toRead, ch == totalChannels - 1);
                if (toRead < newNumSamples)
                    juce::FloatVectorOperations::clear(buffer[ch] + toRead, newNumSamples - toRead);
            }

            if (jobContext.isCompleted())
            {
                jobContext.reset();
                if (!pool->submitTask(&Impl::executeProcessJob, &jobContext))
                    jobContext.markCompleted();
            }

            return;
        }

        if (wasUsingThreading)
        {
            jobContext.waitForCompletion();
            wasUsingThreading = false;
        }

        if (!processorLock.tryEnter())
        {
            for (int ch = 0; ch < newNumChannels * 2; ++ch)
                juce::FloatVectorOperations::clear(buffer[ch], newNumSamples);
            return;
        }

        auto* processor = hostProcessor.get();
        if (processor == nullptr)
        {
            processorLock.exit();
            for (int ch = 0; ch < newNumChannels * 2; ++ch)
                juce::FloatVectorOperations::clear(buffer[ch], newNumSamples);
            return;
        }

        if (!processor->getCallbackLock().tryEnter())
        {
            processorLock.exit();
            for (int ch = 0; ch < newNumChannels * 2; ++ch)
                juce::FloatVectorOperations::clear(buffer[ch], newNumSamples);
            return;
        }

        syncBuffer.setDataToReferTo(buffer, newNumChannels * 2, newNumSamples);
        syncMidiBuffer.clear();

        if (!processor->isSuspended())
        {
            juce::AudioProcessLoadMeasurer::ScopedTimer timer(loadMeasurer, newNumSamples);
            processor->processBlock(syncBuffer, syncMidiBuffer);
        }

        processor->getCallbackLock().exit();
        processorLock.exit();
    }

    void setVisible(bool visible)
    {
        dockVisible = visible;

        if (!qtWidget)
            return;

        if (visible)
        {
            if (!dockId && !dockIdStorage.empty())
            {
                dockId = dockIdStorage.c_str();
                const char* title = dockTitle.empty() ? "atkAudio PluginHost" : dockTitle.c_str();
                obs_frontend_add_dock_by_id(dockId, title, qtWidget);
            }

            // Try to apply pending dock state immediately
            applyPendingDockState();

            // If we still have pending state and parent isn't ready yet, retry after a short delay
            // (parent dock might not be set immediately by OBS)
            if ((hasPendingDockFloating || hasPendingDockGeom || hasPendingDockArea) && !qtWidget->parentWidget())
                QTimer::singleShot(
                    10,
                    qtWidget,
                    [this]()
                    {
                        if (shuttingDown.load(std::memory_order_acquire))
                            return;
                        applyPendingDockState();
                    }
                );

            if (QWidget* parentDock = qtWidget->parentWidget())
            {
                parentDock->show();
                parentDock->raise();
                parentDock->activateWindow();
            }
            else
            {
                qtWidget->show();
            }
        }
        else
        {
            if (QWidget* parentDock = qtWidget->parentWidget())
                parentDock->hide();
            else
                qtWidget->hide();
        }
    }

    void setDockTitle(const std::string& title)
    {
        if (title.empty())
            return;

        dockTitle = title;

        if (!qtWidget)
            return;

        qtWidget->setWindowTitle(dockTitle.c_str());

        if (auto* dock = qobject_cast<QDockWidget*>(qtWidget->parentWidget()))
            dock->setWindowTitle(dockTitle.c_str());
    }

    void applyPendingDockState()
    {
        if (!qtWidget)
            return;

        QWidget* parentDock = qtWidget->parentWidget();
        if (!parentDock)
            return;

        auto* dock = qobject_cast<QDockWidget*>(parentDock);
        if (!dock)
            return;

        // Connect to dock signals if not already connected
        if (!dockSignalsConnected)
            connectDockSignals(dock);

        // Apply pending floating state
        if (hasPendingDockFloating)
        {
            dock->setFloating(pendingDockFloating);
            hasPendingDockFloating = false;
        }

        // Apply geometry for floating windows
        if (hasPendingDockGeom && dock->isFloating())
        {
            if (pendingDockGeom.w > 0 && pendingDockGeom.h > 0)
                dock->setGeometry(pendingDockGeom.x, pendingDockGeom.y, pendingDockGeom.w, pendingDockGeom.h);
            hasPendingDockGeom = false;
        }

        // Apply dock area for docked windows
        if (hasPendingDockArea && !dock->isFloating())
        {
            if (auto* mainWin = qobject_cast<QMainWindow*>(static_cast<QWidget*>(obs_frontend_get_main_window())))
            {
                auto area = static_cast<Qt::DockWidgetArea>(pendingDockArea);
                mainWin->addDockWidget(area, dock);
            }
            hasPendingDockArea = false;
        }
    }

    void connectDockSignals(QDockWidget* dock)
    {
        if (!dock || dockSignalsConnected)
            return;

        // Initialize current state from the dock
        updateDockState();
        applyDockOnTopIfEnabled(dock);

        // Track any state changes from the dock widget. Floating the dock again resets its window flags and
        // transient parent, and OBS can restore them on show, so the on-top setting is re-applied on both.
        dockVisibilityConnection = QObject::connect(
            dock,
            &QDockWidget::visibilityChanged,
            qtWidget,
            [this, dock](bool visible)
            {
                if (shuttingDown.load(std::memory_order_acquire))
                    return;
                updateDockState();
                if (visible)
                    applyDockOnTopIfEnabled(dock);
            }
        );

        dockTopLevelConnection = QObject::connect(
            dock,
            &QDockWidget::topLevelChanged,
            qtWidget,
            [this, dock](bool floating)
            {
                if (shuttingDown.load(std::memory_order_acquire))
                    return;
                updateDockState();
                if (floating)
                    applyDockOnTopIfEnabled(dock);
            }
        );

        dockSignalsConnected = true;
    }

    // When the global setting is off, OBS's default for the dock is left untouched; turning the setting off
    // restores every dock through atk::applyDockOnTopToAll().
    static void applyDockOnTopIfEnabled(QDockWidget* dock)
    {
        if (atk::settings::isPluginHostDockOnTopEnabled())
            atk::applyDockOnTop(dock, true);
    }

    void disconnectDockSignals()
    {
        if (dockVisibilityConnection)
            QObject::disconnect(dockVisibilityConnection);

        if (dockTopLevelConnection)
            QObject::disconnect(dockTopLevelConnection);

        dockVisibilityConnection = QMetaObject::Connection();
        dockTopLevelConnection = QMetaObject::Connection();
        dockSignalsConnected = false;
    }

    void updateDockState()
    {
        if (shuttingDown.load(std::memory_order_acquire) || !qtWidget)
            return;

        // Query current state from the dock widget
        if (auto* dock = qobject_cast<QDockWidget*>(qtWidget->parentWidget()))
        {
            dockVisible = dock->isVisible();
            dockFloating = dock->isFloating();
        }
        else if (qtWidget->isVisible())
        {
            // Widget visible but no parent dock yet
            dockVisible = true;
            dockFloating = false;
        }
    }

    void setDockId(const std::string& id)
    {
        if (id.empty())
            return;

        dockIdStorage = atk::pluginHostDockIdPrefix + id;
    }

    void setParentSourceUuid(const juce::String& sourceUuid)
    {
        juce::ScopedLock lock(processorLock);
        if (auto* hostProc = hostProcessor.get())
            hostProc->setParentSourceUuid(sourceUuid);
    }

    void setOwnerFilterName(const juce::String& filterName)
    {
        juce::ScopedLock lock(processorLock);
        if (auto* hostProc = hostProcessor.get())
            hostProc->setOwnerFilterName(filterName);
    }

    bool isDockVisible() const
    {
        return dockVisible;
    }

    juce::Component* getWindowComponent()
    {
        return mainComponent;
    }

    HostAudioProcessorImpl* getHostProcessor() const
    {
        return hostProcessor.get();
    }

    int getInnerPluginChannelCount() const
    {
        auto* hostProc = getHostProcessor();
        if (!hostProc)
            return 2;

        auto* innerPlugin = hostProc->getInnerPlugin();
        if (!innerPlugin)
            return 2;

        return juce::jmax(innerPlugin->getTotalNumInputChannels(), innerPlugin->getTotalNumOutputChannels());
    }

    void getState(std::string& s)
    {
        juce::MemoryBlock state;

        if (!jobContext.waitForCompletionWithTimeout(std::chrono::milliseconds(STATE_WAIT_TIMEOUT_MS)))
        {
            atk::logging::warning(
                "PluginHost::getState",
                "audio worker did not finish within 3000 ms; state was not saved"
            );
            return;
        }

        s.clear();

        {
            juce::ScopedLock lock(processorLock);
            auto* processor = hostProcessor.get();
            if (processor == nullptr)
                return;

            juce::ScopedLock callbackLock(processor->getCallbackLock());
            processor->getStateInformation(state);
        }
        auto stateString = state.toString().toStdString();

        bool multiEnabled = useThreadPool.load(std::memory_order_acquire);

        // Get dock geometry info
        bool isFloating = dockFloating;
        int dockX = 0, dockY = 0, dockW = 0, dockH = 0;
        int dockArea = 0; // Qt::DockWidgetArea: 1=left, 2=right, 4=top, 8=bottom
        if (qtWidget)
        {
            if (auto* dock = qobject_cast<QDockWidget*>(qtWidget->parentWidget()))
            {
                // isFloating already set from dockFloating state
                auto geom = dock->geometry();
                dockX = geom.x();
                dockY = geom.y();
                dockW = geom.width();
                dockH = geom.height();

                if (!isFloating)
                {
                    if (auto* mainWin =
                            qobject_cast<QMainWindow*>(static_cast<QWidget*>(obs_frontend_get_main_window())))
                    {
                        dockArea = static_cast<int>(mainWin->dockWidgetArea(dock));
                    }
                }
            }
        }

        s = "MULTICORE:"
          + std::string(multiEnabled ? "1" : "0")
          + "\n"
          + "DOCKVISIBLE:"
          + std::string(dockVisible ? "1" : "0")
          + "\n"
          + "DOCKFLOATING:"
          + std::string(isFloating ? "1" : "0")
          + "\n"
          + "DOCKAREA:"
          + std::to_string(dockArea)
          + "\n"
          + "DOCKGEOM:"
          + std::to_string(dockX)
          + ","
          + std::to_string(dockY)
          + ","
          + std::to_string(dockW)
          + ","
          + std::to_string(dockH)
          + "\n"
          + stateString;
    }

    void setState(std::string& s)
    {
        if (s.empty())
            return;

        std::string pluginState = s;
        bool multiEnabled = false;
        bool restoreDockVisible = false;

        // Parse MULTICORE header
        if (pluginState.rfind("MULTICORE:", 0) == 0)
        {
            size_t newlinePos = pluginState.find('\n');
            if (newlinePos != std::string::npos)
            {
                std::string header = pluginState.substr(0, newlinePos);
                multiEnabled = (header.find(":1") != std::string::npos);
                pluginState = pluginState.substr(newlinePos + 1);
                setMultiCoreEnabled(multiEnabled);
            }
        }

        // Parse DOCKVISIBLE header
        if (pluginState.rfind("DOCKVISIBLE:", 0) == 0)
        {
            size_t newlinePos = pluginState.find('\n');
            if (newlinePos != std::string::npos)
            {
                std::string header = pluginState.substr(0, newlinePos);
                restoreDockVisible = (header.find(":1") != std::string::npos);
                pluginState = pluginState.substr(newlinePos + 1);
            }
        }

        // Parse DOCKFLOATING header
        if (pluginState.rfind("DOCKFLOATING:", 0) == 0)
        {
            size_t newlinePos = pluginState.find('\n');
            if (newlinePos != std::string::npos)
            {
                std::string header = pluginState.substr(0, newlinePos);
                pendingDockFloating = (header.find(":1") != std::string::npos);
                hasPendingDockFloating = true;
                pluginState = pluginState.substr(newlinePos + 1);
            }
        }

        // Skip legacy DOCKTAB header if present
        if (pluginState.rfind("DOCKTAB:", 0) == 0)
        {
            size_t newlinePos = pluginState.find('\n');
            if (newlinePos != std::string::npos)
                pluginState = pluginState.substr(newlinePos + 1);
        }

        // Parse DOCKAREA header
        if (pluginState.rfind("DOCKAREA:", 0) == 0)
        {
            size_t newlinePos = pluginState.find('\n');
            if (newlinePos != std::string::npos)
            {
                std::string header = pluginState.substr(9, newlinePos - 9); // Skip "DOCKAREA:"
                pluginState = pluginState.substr(newlinePos + 1);
                pendingDockArea = std::atoi(header.c_str());
                hasPendingDockArea = (pendingDockArea > 0);
            }
        }

        // Parse DOCKGEOM header
        if (pluginState.rfind("DOCKGEOM:", 0) == 0)
        {
            size_t newlinePos = pluginState.find('\n');
            if (newlinePos != std::string::npos)
            {
                std::string header = pluginState.substr(9, newlinePos - 9); // Skip "DOCKGEOM:"
                pluginState = pluginState.substr(newlinePos + 1);

                // Parse geometry: x,y,width,height
                int x = 0, y = 0, w = 0, h = 0;
                if (sscanf(header.c_str(), "%d,%d,%d,%d", &x, &y, &w, &h) == 4)
                {
                    pendingDockGeom = {x, y, w, h};
                    hasPendingDockGeom = true;
                }
            }
        }

        // Restore dock visibility
        if (restoreDockVisible)
            setVisible(true);

        {
            juce::ScopedLock lock(pendingStateLock);
            pendingStateString = pluginState;
        }
        pendingUpdateFlags.fetch_or(UpdateFlags::RestoreState);
        triggerAsyncUpdate();
    }

    void restoreStateOnMessageThread(const std::string& stateString)
    {
        if (stateString.empty())
            return;

        if (!jobContext.waitForCompletionWithTimeout(std::chrono::milliseconds(STATE_WAIT_TIMEOUT_MS)))
        {
            atk::logging::warning(
                "PluginHost::restoreState",
                "audio worker did not finish within 3000 ms; state was not restored"
            );
            return;
        }

        juce::ScopedLock lock(processorLock);
        auto* processor = hostProcessor.get();
        if (processor == nullptr)
            return;

        juce::ScopedLock callbackLock(processor->getCallbackLock());
        juce::MemoryBlock stateData(stateString.data(), stateString.size());
        processor->setStateInformation(stateData.getData(), (int)stateData.getSize());
    }

    bool isMultiCoreEnabled() const
    {
        return useThreadPool.load(std::memory_order_acquire);
    }

    void setMultiCoreEnabled(bool enabled)
    {
        bool wasEnabled = useThreadPool.exchange(enabled, std::memory_order_acq_rel);

        if (enabled && !wasEnabled)
        {
            auto* pool = atk::RealtimeThreadPool::getInstance();
            if (pool && !pool->isReady())
                pool->initialize();
        }
        else if (!enabled && wasEnabled)
        {
            jobContext.waitForCompletion();
        }
    }

    float getCpuLoad() const
    {
        std::lock_guard<std::mutex> lock(timerMutex);
        float currentLoad = static_cast<float>(loadMeasurer.getLoadAsProportion());

        auto now = juce::Time::getMillisecondCounterHiRes();
        if (currentLoad >= peakCpuLoad)
        {
            peakCpuLoad = currentLoad;
            peakCpuTime = now;
        }
        else if (now - peakCpuTime > 3000.0)
        {
            peakCpuLoad = currentLoad;
            peakCpuTime = now;
        }

        return peakCpuLoad;
    }

    int getLatencyMs() const
    {
        std::lock_guard<std::mutex> lock(timerMutex);
        if (sampleRate <= 0.0)
            return 0;

        auto* hostProc = hostProcessor.get();
        if (!hostProc)
            return 0;

        auto* innerPlugin = hostProc->getInnerPlugin();
        if (!innerPlugin)
            return 0;

        int latencySamples = innerPlugin->getLatencySamples();

        bool mtEnabled = useThreadPool.load(std::memory_order_acquire);

        if (mtEnabled)
            latencySamples += outputFifo.getNumReady();

        int currentLatencyMs = 0;
        if (latencySamples > 0)
            currentLatencyMs = static_cast<int>(std::round(latencySamples / sampleRate * 1000.0));

        // Peak hold for 3 seconds
        auto now = std::chrono::steady_clock::now();
        if (currentLatencyMs >= peakLatencyMs)
        {
            peakLatencyMs = currentLatencyMs;
            peakLatencyTime = now;
        }
        else
        {
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - peakLatencyTime).count();
            if (elapsed > 3000)
                peakLatencyMs = currentLatencyMs;
        }

        if (!mtEnabled)
            return currentLatencyMs;

        return peakLatencyMs;
    }

private:
    juce::CriticalSection processorLock;
    std::unique_ptr<HostAudioProcessor> hostProcessor;
    HostEditorComponent* mainComponent = nullptr;
    atk::JuceQtWidget* qtWidget = nullptr;
    const char* dockId = nullptr;
    std::string dockIdStorage;
    std::string dockTitle;
    QMetaObject::Connection dockVisibilityConnection;
    QMetaObject::Connection dockTopLevelConnection;
    std::atomic<bool> shuttingDown{false};
    bool obsExiting = false;
    bool dockVisible = false;
    bool dockFloating = true; // Default to floating when no state is loaded
    bool dockSignalsConnected = false;
    bool pendingDockFloating = false;
    bool hasPendingDockFloating = false;

    struct DockGeom
    {
        int x, y, w, h;
    };

    DockGeom pendingDockGeom{};
    bool hasPendingDockGeom = false;
    int pendingDockArea = 0;
    bool hasPendingDockArea = false;

    juce::AudioBuffer<float> syncBuffer;
    juce::MidiBuffer syncMidiBuffer;

    atk::FifoBuffer inputFifo;
    atk::FifoBuffer outputFifo;
    juce::AudioBuffer<float> workerBuffer;
    juce::MidiBuffer workerMidiBuffer;
    ProcessJobContext jobContext;

    int numChannels = 0;
    int numSamples = 0;
    double sampleRate = 0.0;

    bool isPrepared = false;
    std::atomic<bool> useThreadPool{false};

    juce::AudioProcessLoadMeasurer loadMeasurer;

    mutable float peakCpuLoad = 0.0f;
    mutable double peakCpuTime = 0.0;

    mutable std::mutex timerMutex;

    std::mutex mtProcessMutex;

    mutable int peakLatencyMs = 0;
    mutable std::chrono::steady_clock::time_point peakLatencyTime;
};

void atk::PluginHost::prepare(int numChannels, int maxNumSamples, double sampleRate)
{
    pImpl->prepare(numChannels, maxNumSamples, sampleRate);
}

void atk::PluginHost::process(float** buffer, int numChannels, int numSamples, double sampleRate)
{
    pImpl->process(buffer, numChannels, numSamples, sampleRate);
}

void atk::PluginHost::setSidechainSelected(bool selected)
{
    pImpl->setSidechainSelected(selected);
}

void atk::PluginHost::getState(std::string& s)
{
    pImpl->getState(s);
}

void atk::PluginHost::setState(std::string& s)
{
    pImpl->setState(s);
}

juce::Component* atk::PluginHost::getWindowComponent()
{
    return pImpl->getWindowComponent();
}

int atk::PluginHost::getInnerPluginChannelCount() const
{
    if (!pImpl)
        return 2; // Default to stereo

    return pImpl->getInnerPluginChannelCount();
}

bool atk::PluginHost::isMultiCoreEnabled() const
{
    if (!pImpl)
        return false;

    return pImpl->isMultiCoreEnabled();
}

void atk::PluginHost::setMultiCoreEnabled(bool enabled)
{
    if (!pImpl)
        return;

    pImpl->setMultiCoreEnabled(enabled);
}

float atk::PluginHost::getCpuLoad() const
{
    if (!pImpl)
        return 0.0f;

    return pImpl->getCpuLoad();
}

int atk::PluginHost::getLatencyMs() const
{
    if (!pImpl)
        return 0;

    return pImpl->getLatencyMs();
}

void atk::PluginHost::setVisible(bool visible)
{
    if (!pImpl)
        return;

    auto doUi = [this, visible]()
    {
        pImpl->setVisible(visible);
    };

    if (juce::MessageManager::getInstance()->isThisTheMessageThread())
        doUi();
    else
        juce::MessageManager::callAsync(doUi);
}

void atk::PluginHost::setDockId(const std::string& id)
{
    if (!pImpl)
        return;

    pImpl->setDockId(id);
}

void atk::PluginHost::setParentSource(void* parentSource)
{
    if (!pImpl)
        return;

    auto* source = static_cast<obs_source_t*>(parentSource);
    const char* sourceUuid = source != nullptr ? obs_source_get_uuid(source) : nullptr;
    pImpl->setParentSourceUuid(sourceUuid != nullptr ? juce::String(sourceUuid) : juce::String());
}

void atk::PluginHost::setDockTitle(const std::string& title)
{
    if (!pImpl)
        return;

    pImpl->setOwnerFilterName(juce::String::fromUTF8(title.c_str()));

    if (title.empty())
        return;

    auto doUi = [this, title]()
    {
        pImpl->setDockTitle(title);
    };

    if (juce::MessageManager::getInstance()->isThisTheMessageThread())
        doUi();
    else
        juce::MessageManager::callAsync(doUi);
}

bool atk::PluginHost::isDockVisible() const
{
    if (!pImpl)
        return false;

    return pImpl->isDockVisible();
}

void atk::PluginHost::setOwnerFilterName(const std::string& filterName)
{
    if (!pImpl)
        return;

    pImpl->setOwnerFilterName(juce::String::fromUTF8(filterName.c_str()));
}

atk::PluginHost::PluginHost()
{
    pImpl = std::make_unique<Impl>();
}

atk::PluginHost::~PluginHost()
{
    auto* impl = pImpl.release();
    if (impl == nullptr)
        return;

    if (auto* app = QCoreApplication::instance())
    {
        // Defer actual teardown to the Qt event queue so it runs outside
        // the active JUCE dispatch batch on Linux.
        QMetaObject::invokeMethod(app, [impl]() { delete impl; }, Qt::QueuedConnection);
        return;
    }

    if (auto* mm = juce::MessageManager::getInstanceWithoutCreating())
    {
        if (mm->isThisTheMessageThread())
        {
            delete impl;
            return;
        }
    }

    atk::atkAudioModule::destroyOnMessageThread([impl]() { delete impl; });
}
