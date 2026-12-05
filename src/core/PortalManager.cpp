#include "PortalManager.hpp"
#include "../helpers/Log.hpp"
#include "../helpers/MiscFunctions.hpp"
#include "ext-image-copy-capture-v1.hpp"
#include "ext-workspace-v1.hpp"
#include "hyprland-workspace-image-capture-source-v1.hpp"
#include "xdg-output-unstable-v1.hpp"

#include <hyprutils/eventLoop/EventLoop.hpp>
#include <pipewire/pipewire.h>
#include <sdbus-c++/Types.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

using namespace Hyprutils::EventLoop;

SOutput::SOutput(SP<CCWlOutput> output_) : output(output_) {
    output->setName([this](CCWlOutput* o, const char* name_) {
        if (!name_)
            return;

        name = name_;

        Debug::log(LOG, "Found output name {}", name);
    });
    output->setMode([this](CCWlOutput* r, uint32_t flags, int32_t width_, int32_t height_, int32_t refresh) {
        // wl_output reports mHz, 0 means unknown
        if (refresh > 0)
            refreshRate = refresh / 1000.F;

        width  = width_;
        height = height_;
    });
    output->setGeometry(
        [this](CCWlOutput* r, int32_t x_, int32_t y_, int32_t physical_width, int32_t physical_height, int32_t subpixel, const char* make, const char* model, int32_t transform_) {
            transform = (wl_output_transform)transform_;
            x         = x_;
            y         = y_;
        });
    output->setScale([this](CCWlOutput* r, uint32_t factor_) { scale = factor_; });
    output->setDone([](CCWlOutput* r) {
        if (g_pPortalManager->m_sPortals.inputCapture != nullptr)
            g_pPortalManager->m_sPortals.inputCapture->zonesChanged();
    });
}

void CPortalManager::setupXDGOutput(SOutput* output) {
    if (!m_sWaylandConnection.xdgOutputManager || !output || output->xdgOutput)
        return;

    output->xdgOutput = makeShared<CCZxdgOutputV1>(m_sWaylandConnection.xdgOutputManager->sendGetXdgOutput(output->output->resource()));

    output->xdgOutput->setLogicalPosition([output](CCZxdgOutputV1* r, int32_t x, int32_t y) {
        output->logicalX             = x;
        output->logicalY             = y;
        output->logicalPositionValid = true;
    });
    output->xdgOutput->setLogicalSize([output](CCZxdgOutputV1* r, int32_t width, int32_t height) {
        output->logicalWidth     = width;
        output->logicalHeight    = height;
        output->logicalSizeValid = true;
    });
    output->xdgOutput->setDone([](CCZxdgOutputV1* r) {
        if (g_pPortalManager->m_sPortals.inputCapture != nullptr)
            g_pPortalManager->m_sPortals.inputCapture->zonesChanged();
    });
}

CPortalManager::CPortalManager() {
    const auto XDG_CONFIG_HOME = getenv("XDG_CONFIG_HOME");
    const auto HOME            = getenv("HOME");

    if (!HOME && !XDG_CONFIG_HOME)
        Debug::log(WARN, "neither $HOME nor $XDG_CONFIG_HOME is present in env");

    std::string path =
        (!XDG_CONFIG_HOME && !HOME) ? "/tmp/xdph.conf" : (XDG_CONFIG_HOME ? std::string{XDG_CONFIG_HOME} + "/hypr/xdph.conf" : std::string{HOME} + "/.config/hypr/xdph.conf");

    m_sConfig.config = std::make_unique<Hyprlang::CConfig>(path.c_str(), Hyprlang::SConfigOptions{.allowMissingConfig = true});

    m_sConfig.config->addConfigValue("general:toplevel_dynamic_bind", Hyprlang::INT{0L});
    m_sConfig.config->addConfigValue("screencopy:max_fps", Hyprlang::INT{120L});
    m_sConfig.config->addConfigValue("screencopy:allow_token_by_default", Hyprlang::INT{0L});
    m_sConfig.config->addConfigValue("screencopy:custom_picker_binary", Hyprlang::STRING{""});
    m_sConfig.config->addConfigValue("screencopy:force_shm", Hyprlang::INT{0L});
    m_sConfig.config->addConfigValue("screencopy:cursor_mode", Hyprlang::INT{0L});
    m_sConfig.config->addConfigValue("filechooser:custom_picker_binary", Hyprlang::STRING{""});

    m_sConfig.config->commence();
    m_sConfig.config->parse();
}

void CPortalManager::onGlobal(uint32_t name, const char* interface, uint32_t version) {
    const std::string INTERFACE = interface;

    Debug::log(LOG, " | Got interface: {} (ver {})", INTERFACE, version);

    if (INTERFACE == zwlr_screencopy_manager_v1_interface.name && m_sPipewire.loop) {
        m_sPortals.screencopy = std::make_unique<CScreencopyPortal>(makeShared<CCZwlrScreencopyManagerV1>(
            (wl_proxy*)wl_registry_bind((wl_registry*)m_sWaylandConnection.registry->resource(), name, &zwlr_screencopy_manager_v1_interface, version)));
    }

    if (INTERFACE == hyprland_global_shortcuts_manager_v1_interface.name) {
        m_sPortals.globalShortcuts = std::make_unique<CGlobalShortcutsPortal>(makeShared<CCHyprlandGlobalShortcutsManagerV1>(
            (wl_proxy*)wl_registry_bind((wl_registry*)m_sWaylandConnection.registry->resource(), name, &hyprland_global_shortcuts_manager_v1_interface, version)));
    }
    if (INTERFACE == hyprland_input_capture_manager_v1_interface.name) {
        // v1 can't destroy sessions, and our handles send the v2 destroy request regardless
        if (version < 2)
            Debug::log(WARN, "InputCapture requires hyprland_input_capture_manager_v1 version 2, got {}, disabling", version);
        else
            m_sPortals.inputCapture = std::make_unique<CInputCapturePortal>(makeShared<CCHyprlandInputCaptureManagerV1>(
                (wl_proxy*)wl_registry_bind((wl_registry*)m_sWaylandConnection.registry->resource(), name, &hyprland_input_capture_manager_v1_interface, std::min(version, 2u))));
    } else if (INTERFACE == zxdg_output_manager_v1_interface.name) {
        m_sWaylandConnection.xdgOutputManager = makeShared<CCZxdgOutputManagerV1>(
            (wl_proxy*)wl_registry_bind((wl_registry*)m_sWaylandConnection.registry->resource(), name, &zxdg_output_manager_v1_interface, std::min(version, 3u)));

        for (auto& output : m_vOutputs)
            setupXDGOutput(output.get());
    } else if (INTERFACE == hyprland_toplevel_export_manager_v1_interface.name) {
        m_sWaylandConnection.hyprlandToplevelMgr = makeShared<CCHyprlandToplevelExportManagerV1>(
            (wl_proxy*)wl_registry_bind((wl_registry*)m_sWaylandConnection.registry->resource(), name, &hyprland_toplevel_export_manager_v1_interface, version));
    }

    else if (INTERFACE == wl_output_interface.name) {
        const auto POUTPUT = m_vOutputs
                                 .emplace_back(std::make_unique<SOutput>(makeShared<CCWlOutput>(
                                     (wl_proxy*)wl_registry_bind((wl_registry*)m_sWaylandConnection.registry->resource(), name, &wl_output_interface, version))))
                                 .get();
        POUTPUT->id        = name;
        setupXDGOutput(POUTPUT);
    }

    else if (INTERFACE == zwp_linux_dmabuf_v1_interface.name) {
        if (version < 4) {
            Debug::log(ERR, "cannot use linux_dmabuf with ver < 4");
            return;
        }

        m_sWaylandConnection.linuxDmabuf =
            makeShared<CCZwpLinuxDmabufV1>((wl_proxy*)wl_registry_bind((wl_registry*)m_sWaylandConnection.registry->resource(), name, &zwp_linux_dmabuf_v1_interface, version));
        m_sWaylandConnection.linuxDmabufFeedback = makeShared<CCZwpLinuxDmabufFeedbackV1>(m_sWaylandConnection.linuxDmabuf->sendGetDefaultFeedback());

        m_sWaylandConnection.linuxDmabufFeedback->setMainDevice([this](CCZwpLinuxDmabufFeedbackV1* r, wl_array* device_arr) {
            Debug::log(LOG, "[core] dmabufFeedbackMainDevice");

            if (m_sWaylandConnection.dma.done)
                return;

            RASSERT(!m_sWaylandConnection.gbm, "double dmabuf feedback");

            dev_t device;
            assert(device_arr->size == sizeof(device));
            memcpy(&device, device_arr->data, sizeof(device));

            drmDevice* drmDev;
            if (drmGetDeviceFromDevId(device, /* flags */ 0, &drmDev) != 0) {
                Debug::log(WARN, "[dmabuf] unable to open main device?");
                exit(1);
            }

            m_sWaylandConnection.gbmDevice = createGBMDevice(drmDev);
        });
        m_sWaylandConnection.linuxDmabufFeedback->setFormatTable([this](CCZwpLinuxDmabufFeedbackV1* r, int fd, uint32_t size) {
            const sdbus::UnixFd TABLEFD{fd, sdbus::adopt_fd};
            Debug::log(TRACE, "[core] dmabufFeedbackFormatTable");

            if (m_sWaylandConnection.dma.done)
                return;

            m_vDMABUFMods.clear();

            m_sWaylandConnection.dma.formatTable = mmap(NULL, size, PROT_READ, MAP_PRIVATE, TABLEFD.get(), 0);

            if (m_sWaylandConnection.dma.formatTable == MAP_FAILED) {
                Debug::log(ERR, "[core] format table failed to mmap");
                m_sWaylandConnection.dma.formatTable     = nullptr;
                m_sWaylandConnection.dma.formatTableSize = 0;
                return;
            }

            m_sWaylandConnection.dma.formatTableSize = size;
        });
        m_sWaylandConnection.linuxDmabufFeedback->setDone([this](CCZwpLinuxDmabufFeedbackV1* r) {
            Debug::log(TRACE, "[core] dmabufFeedbackDone");

            if (m_sWaylandConnection.dma.done)
                return;

            if (m_sWaylandConnection.dma.formatTable)
                munmap(m_sWaylandConnection.dma.formatTable, m_sWaylandConnection.dma.formatTableSize);

            m_sWaylandConnection.dma.formatTable     = nullptr;
            m_sWaylandConnection.dma.formatTableSize = 0;
            m_sWaylandConnection.dma.done            = true;
        });
        m_sWaylandConnection.linuxDmabufFeedback->setTrancheTargetDevice([this](CCZwpLinuxDmabufFeedbackV1* r, wl_array* device_arr) {
            Debug::log(TRACE, "[core] dmabufFeedbackTrancheTargetDevice");

            if (m_sWaylandConnection.dma.done)
                return;

            dev_t device;
            assert(device_arr->size == sizeof(device));
            memcpy(&device, device_arr->data, sizeof(device));

            drmDevice* drmDev;
            if (drmGetDeviceFromDevId(device, /* flags */ 0, &drmDev) != 0)
                return;

            if (m_sWaylandConnection.gbmDevice) {
                drmDevice* drmDevRenderer = NULL;
                drmGetDevice2(gbm_device_get_fd(m_sWaylandConnection.gbmDevice), /* flags */ 0, &drmDevRenderer);
                m_sWaylandConnection.dma.deviceUsed = drmDevicesEqual(drmDevRenderer, drmDev);
            } else {
                m_sWaylandConnection.gbmDevice      = createGBMDevice(drmDev);
                m_sWaylandConnection.dma.deviceUsed = m_sWaylandConnection.gbm;
            }
        });
        m_sWaylandConnection.linuxDmabufFeedback->setTrancheFormats([this](CCZwpLinuxDmabufFeedbackV1* r, wl_array* indices) {
            Debug::log(TRACE, "[core] dmabufFeedbackTrancheFormats");

            if (m_sWaylandConnection.dma.done)
                return;

            if (!m_sWaylandConnection.dma.deviceUsed || !m_sWaylandConnection.dma.formatTable)
                return;

            struct fm_entry {
                uint32_t format;
                uint32_t padding;
                uint64_t modifier;
            };
            // An entry in the table has to be 16 bytes long
            assert(sizeof(struct fm_entry) == 16);

            uint32_t  n_modifiers = m_sWaylandConnection.dma.formatTableSize / sizeof(struct fm_entry);
            fm_entry* fm_entry    = (struct fm_entry*)m_sWaylandConnection.dma.formatTable;
            uint16_t* idx;

            for (idx = (uint16_t*)indices->data; (const char*)idx < (const char*)indices->data + indices->size; idx++) {
                if (*idx >= n_modifiers)
                    continue;

                m_vDMABUFMods.push_back({(fm_entry + *idx)->format, (fm_entry + *idx)->modifier});
            }
        });
        m_sWaylandConnection.linuxDmabufFeedback->setTrancheDone([this](CCZwpLinuxDmabufFeedbackV1* r) {
            Debug::log(TRACE, "[core] dmabufFeedbackTrancheDone");

            if (m_sWaylandConnection.dma.done)
                return;

            m_sWaylandConnection.dma.deviceUsed = false;
        });

    }

    else if (INTERFACE == wl_shm_interface.name)
        m_sWaylandConnection.shm = makeShared<CCWlShm>((wl_proxy*)wl_registry_bind((wl_registry*)m_sWaylandConnection.registry->resource(), name, &wl_shm_interface, version));

    else if (INTERFACE == zwlr_foreign_toplevel_manager_v1_interface.name) {
        m_sHelpers.toplevel = std::make_unique<CToplevelManager>(name, version);

        // remove when another fix is found for https://github.com/hyprwm/xdg-desktop-portal-hyprland/issues/147
        if (!std::any_cast<Hyprlang::INT>(m_sConfig.config->getConfigValue("general:toplevel_dynamic_bind")))
            m_sHelpers.toplevel->activate();
    }

    else if (INTERFACE == hyprland_toplevel_mapping_manager_v1_interface.name) {
        m_sHelpers.toplevelMapping = std::make_unique<CToplevelMappingManager>(makeShared<CCHyprlandToplevelMappingManagerV1>(
            (wl_proxy*)wl_registry_bind((wl_registry*)m_sWaylandConnection.registry->resource(), name, &hyprland_toplevel_mapping_manager_v1_interface, version)));
    }

    else if (INTERFACE == ext_workspace_manager_v1_interface.name) {
        m_sHelpers.workspaceTracker = std::make_unique<CWorkspaceTracker>(makeShared<CCExtWorkspaceManagerV1>(
            (wl_proxy*)wl_registry_bind((wl_registry*)m_sWaylandConnection.registry->resource(), name, &ext_workspace_manager_v1_interface, 1)));
    }

    else if (INTERFACE == ext_image_copy_capture_manager_v1_interface.name) {
        m_sWaylandConnection.icc = makeShared<CCExtImageCopyCaptureManagerV1>(
            (wl_proxy*)wl_registry_bind((wl_registry*)m_sWaylandConnection.registry->resource(), name, &ext_image_copy_capture_manager_v1_interface, 1));
    }

    else if (INTERFACE == hyprland_workspace_image_capture_source_manager_v1_interface.name) {
        m_sWaylandConnection.workspaceSource = makeShared<CCHyprlandWorkspaceImageCaptureSourceManagerV1>(
            (wl_proxy*)wl_registry_bind((wl_registry*)m_sWaylandConnection.registry->resource(), name, &hyprland_workspace_image_capture_source_manager_v1_interface, 1));
    }
}

void CPortalManager::onGlobalRemoved(uint32_t name) {
    const auto OUTPUT = std::ranges::find_if(m_vOutputs, [&](const auto& other) { return other->id == name; });
    if (OUTPUT != m_vOutputs.end() && m_sPortals.screencopy)
        m_sPortals.screencopy->onOutputRemoved((*OUTPUT)->name);

    std::erase_if(m_vOutputs, [&](const auto& other) { return other->id == name; });
}

void CPortalManager::init() {
    auto loop = Hyprutils::EventLoop::IEventLoop::create();
    if (!loop) {
        Debug::log(CRIT, "Couldn't create the event loop ({})", loop.error());
        exit(1);
    }

    m_sEventLoop.loop = *loop;

    try {
        m_pConnection = sdbus::createSessionBusConnection(sdbus::ServiceName{"org.freedesktop.impl.portal.desktop.hyprland"});
    } catch (std::exception& e) {
        Debug::log(CRIT, "Couldn't create the dbus connection ({})", e.what());
        exit(1);
    }

    if (!m_pConnection) {
        Debug::log(CRIT, "Couldn't connect to dbus");
        exit(1);
    }

    // init wayland connection
    m_sWaylandConnection.display = wl_display_connect(nullptr);

    if (!m_sWaylandConnection.display) {
        Debug::log(CRIT, "Couldn't connect to a wayland compositor");
        exit(1);
    }

    if (const auto ENV = getenv("XDG_CURRENT_DESKTOP"); ENV) {
        Debug::log(LOG, "XDG_CURRENT_DESKTOP set to {}", ENV);

        if (std::string(ENV) != "Hyprland")
            Debug::log(WARN, "Not running on hyprland, some features might be unavailable");
    } else {
        Debug::log(WARN, "XDG_CURRENT_DESKTOP unset, running on an unknown desktop");
    }

    m_sWaylandConnection.registry = makeShared<CCWlRegistry>((wl_proxy*)wl_display_get_registry(m_sWaylandConnection.display));
    m_sWaylandConnection.registry->setGlobal([this](CCWlRegistry* r, uint32_t name, const char* iface, uint32_t ver) { onGlobal(name, iface, ver); });
    m_sWaylandConnection.registry->setGlobalRemove([this](CCWlRegistry* r, uint32_t name) { onGlobalRemoved(name); });

    pw_init(nullptr, nullptr);
    m_sPipewire.loop = pw_loop_new(nullptr);

    if (!m_sPipewire.loop)
        Debug::log(ERR, "Pipewire: refused to create a loop. Screensharing will not work.");
    else
        pw_loop_enter(m_sPipewire.loop);

    Debug::log(LOG, "Gathering exported interfaces");

    if (wl_display_roundtrip(m_sWaylandConnection.display) < 0) {
        Debug::log(CRIT, "[core] Wayland registry roundtrip failed: {}", strerror(errno));
        return;
    }
    // A second roundtrip lets per-output protocol objects created from registry
    // globals, such as xdg_output, receive their initial state.
    if (wl_display_roundtrip(m_sWaylandConnection.display) < 0) {
        Debug::log(CRIT, "[core] Wayland output roundtrip failed: {}", strerror(errno));
        return;
    }

    if (!m_sPortals.screencopy)
        Debug::log(WARN, "Screencopy not started: compositor doesn't support zwlr_screencopy_v1 or pw refused a loop");
    else {
        if (m_sWaylandConnection.hyprlandToplevelMgr)
            m_sPortals.screencopy->appendToplevelExport(m_sWaylandConnection.hyprlandToplevelMgr);
        if (m_sWaylandConnection.icc)
            m_sPortals.screencopy->appendICC(m_sWaylandConnection.icc);
        if (m_sWaylandConnection.workspaceSource)
            m_sPortals.screencopy->appendHLWorkspace(m_sWaylandConnection.workspaceSource);
    }

    if (!inShellPath("grim"))
        Debug::log(WARN, "grim not found. Screenshots will not work.");
    else {
        m_sPortals.screenshot = std::make_unique<CScreenshotPortal>();

        if (!inShellPath("slurp"))
            Debug::log(WARN, "slurp not found. You won't be able to select a region when screenshotting.");

        if (!inShellPath("slurp") && !inShellPath("hyprpicker"))
            Debug::log(WARN, "Neither slurp nor hyprpicker found. You won't be able to pick colors.");
        else if (!inShellPath("hyprpicker"))
            Debug::log(INFO, "hyprpicker not found. We suggest to use hyprpicker for color picking to be less meh.");
    }

    if (const auto FILE_PICKER = CFileChooserPortal::pickerBinary(); !inShellPath(FILE_PICKER))
        Debug::log(WARN, "{} not found. The file chooser will not work.", FILE_PICKER);
    else
        m_sPortals.fileChooser = std::make_unique<CFileChooserPortal>();

    if (wl_display_roundtrip(m_sWaylandConnection.display) < 0) {
        Debug::log(CRIT, "[core] Wayland initialization roundtrip failed: {}", strerror(errno));
        return;
    }

    startEventLoop();
}

bool CPortalManager::processWaylandEvents(bool read) {
    const auto DISPLAY = m_sWaylandConnection.display;

    if (read) {
        if (wl_display_prepare_read(DISPLAY) == 0) {
            if (wl_display_read_events(DISPLAY) < 0) {
                Debug::log(CRIT, "[core] Wayland read failed: {}", strerror(errno));
                return false;
            }
        } else if (errno != EAGAIN) {
            Debug::log(CRIT, "[core] Wayland prepare read failed: {}", strerror(errno));
            return false;
        }
        // EAGAIN means there are already queued events. Dispatch them below
        // without a blocking read; poll will report any remaining socket data.
    }

    int  dispatched = 0;
    bool wantsWrite = false;
    do {
        dispatched = wl_display_dispatch_pending(DISPLAY);
        if (dispatched < 0) {
            Debug::log(CRIT, "[core] Wayland dispatch failed: {}", strerror(errno));
            return false;
        }

        wantsWrite = wl_display_flush(DISPLAY) < 0;
        if (wantsWrite && errno != EAGAIN) {
            Debug::log(CRIT, "[core] Wayland flush failed: {}", strerror(errno));
            return false;
        }
    } while (dispatched > 0);

    // a full socket keeps the rest of the requests buffered, flush them once it drains
    if (!m_sEventLoop.wayland || wantsWrite == m_sEventLoop.waylandWantsWrite)
        return true;

    const FdEventMask MASK = wantsWrite ? eEventMask::READABLE | eEventMask::WRITABLE : FdEventMask{eEventMask::READABLE};
    if (const auto RESULT = m_sEventLoop.wayland->setMask(MASK); !RESULT) {
        Debug::log(CRIT, "[core] Couldn't update the Wayland event mask: {}", RESULT.error());
        return false;
    }

    m_sEventLoop.waylandWantsWrite = wantsWrite;
    return true;
}

SP<IFDSource> CPortalManager::addCoreSource(int fd, const char* name, std::function<void(FdEventMask)>&& callback) {
    // the library keeps owning its fd, the event loop owns a duplicate
    Hyprutils::OS::CFileDescriptor duplicated{fcntl(fd, F_DUPFD_CLOEXEC, 0)};
    if (!duplicated.isValid()) {
        Debug::log(CRIT, "[core] Couldn't duplicate the {} fd: {}", name, strerror(errno));
        return nullptr;
    }

    auto source = m_sEventLoop.loop->addFD(std::move(duplicated), eEventMask::READABLE, [this, name, callback = std::move(callback)](IFDSource& self, FdEventMask events) {
        if (m_bTerminate)
            return;

        callback(events);

        if (m_bTerminate || !(events & (eEventMask::HUP | eEventMask::ERROR)))
            return;

        Debug::log(CRIT, "[core] Disconnected from {}", name);
        (void)self.setMask(eEventMask::EMPTY);
        terminate();
    });

    if (!source) {
        Debug::log(CRIT, "[core] Couldn't add the {} fd to the event loop: {}", name, source.error());
        return nullptr;
    }

    return *source;
}

void CPortalManager::processDBusEvents() {
    try {
        while (m_pConnection->processPendingEvent()) {
            ;
        }
    } catch (const sdbus::Error& e) {
        Debug::log(CRIT, "[core] D-Bus processing failed: {}", e.what());
        terminate();
    }
}

void CPortalManager::updateDBusPollData() {
    // sd-bus wants its poll data refreshed before every sleep: queued writes need
    // writability, and pending method call timeouts or already read messages need a wakeup
    sdbus::IConnection::PollData pollData;
    try {
        pollData = m_pConnection->getEventLoopPollData();
    } catch (const sdbus::Error& e) {
        Debug::log(CRIT, "[core] Couldn't get the D-Bus poll data: {}", e.what());
        terminate();
        return;
    }

    if (const bool WANTS_WRITE = pollData.events & POLLOUT; WANTS_WRITE != m_sEventLoop.dbusWantsWrite) {
        const FdEventMask MASK = WANTS_WRITE ? eEventMask::READABLE | eEventMask::WRITABLE : FdEventMask{eEventMask::READABLE};
        if (const auto RESULT = m_sEventLoop.dbus->setMask(MASK); !RESULT) {
            Debug::log(CRIT, "[core] Couldn't update the D-Bus event mask: {}", RESULT.error());
            terminate();
            return;
        }

        m_sEventLoop.dbusWantsWrite = WANTS_WRITE;
    }

    if (pollData.timeout == m_sEventLoop.dbusDeadline)
        return;

    m_sEventLoop.dbusDeadline = pollData.timeout;

    const auto                                         RELATIVE = pollData.getRelativeTimeout();
    std::optional<std::chrono::steady_clock::duration> timeout;
    if (RELATIVE != std::chrono::microseconds::max())
        timeout = std::chrono::duration_cast<std::chrono::steady_clock::duration>(RELATIVE);

    m_sEventLoop.dbusTimeout->updateTimeout(timeout);
}

void CPortalManager::startEventLoop() {
    const auto DBUS_POLL_DATA = m_pConnection->getEventLoopPollData();

    m_sEventLoop.dbus = addCoreSource(DBUS_POLL_DATA.fd, "D-Bus", [this](FdEventMask events) {
        if (events & (eEventMask::READABLE | eEventMask::WRITABLE))
            processDBusEvents();
    });

    // signalled by sdbus-c++ when messages got queued up outside of our processing, e.g. during a sync call
    m_sEventLoop.dbusEvent = addCoreSource(DBUS_POLL_DATA.eventFd, "D-Bus events", [this](FdEventMask events) {
        if (events & eEventMask::READABLE)
            processDBusEvents();
    });

    m_sEventLoop.dbusTimeout = m_sEventLoop.loop->addTimer(std::nullopt, [this](ITimer&) {
        // re-armed by the poll data refresh after this dispatch
        m_sEventLoop.dbusDeadline = std::chrono::microseconds::max();

        if (!m_bTerminate)
            processDBusEvents();
    });

    m_sEventLoop.wayland = addCoreSource(wl_display_get_fd(m_sWaylandConnection.display), "Wayland", [this](FdEventMask events) {
        if (!(events & (eEventMask::READABLE | eEventMask::WRITABLE)))
            return;

        if (!processWaylandEvents(sc<bool>(events & eEventMask::READABLE)))
            terminate();
    });

    if (m_sPipewire.loop) {
        m_sEventLoop.pipewire = addCoreSource(pw_loop_get_fd(m_sPipewire.loop), "PipeWire", [this](FdEventMask events) {
            if (!(events & eEventMask::READABLE))
                return;

            while (pw_loop_iterate(m_sPipewire.loop, 0) != 0) {
                ;
            }
        });
    }

    // whatever the callbacks queued up, dispatch and flush before going to sleep
    m_sEventLoop.waylandFlush = m_sEventLoop.loop->addPostDispatch([this] {
        if (!m_bTerminate && !processWaylandEvents(false))
            terminate();
    });

    // last, Wayland events can emit D-Bus signals
    m_sEventLoop.dbusPoll = m_sEventLoop.loop->addPostDispatch([this] {
        if (!m_bTerminate)
            updateDBusPollData();
    });

    if (!m_sEventLoop.dbus || !m_sEventLoop.dbusEvent || !m_sEventLoop.wayland || (m_sPipewire.loop && !m_sEventLoop.pipewire))
        Debug::log(CRIT, "[core] Couldn't set up the event loop");
    else {
        updateDBusPollData();

        if (const auto RESULT = m_sEventLoop.loop->enterLoop(); !RESULT)
            Debug::log(CRIT, "[core] Event loop failed: {}", RESULT.error());
    }

    Debug::log(ERR, "[core] Terminated");

    m_sPortals.globalShortcuts.reset();
    m_sPortals.screencopy.reset();
    m_sPortals.screenshot.reset();
    m_sHelpers.toplevel.reset();
    m_sHelpers.toplevelMapping.reset();
    m_sHelpers.workspaceTracker.reset();
    m_sPortals.inputCapture.reset();
    m_sPortals.fileChooser.reset();

    m_pConnection.reset();

    // portal teardown may still queue timers, so the loop goes last
    m_sEventLoop = {};

    pw_loop_leave(m_sPipewire.loop);
    pw_loop_destroy(m_sPipewire.loop);
    releaseWayland();
}

sdbus::IConnection* CPortalManager::getConnection() {
    return m_pConnection.get();
}

SOutput* CPortalManager::getOutputFromName(const std::string& name) {
    for (auto& o : m_vOutputs) {
        if (o->name == name)
            return o.get();
    }
    return nullptr;
}

std::vector<std::unique_ptr<SOutput>> const& CPortalManager::getAllOutputs() {
    return m_vOutputs;
}

static char* gbm_find_render_node(drmDevice* device) {
    drmDevice* devices[64];
    char*      render_node = NULL;

    int        n = drmGetDevices2(0, devices, sizeof(devices) / sizeof(devices[0]));
    for (int i = 0; i < n; ++i) {
        drmDevice* dev = devices[i];
        if (device && !drmDevicesEqual(device, dev)) {
            continue;
        }
        if (!(dev->available_nodes & (1 << DRM_NODE_RENDER)))
            continue;

        render_node = strdup(dev->nodes[DRM_NODE_RENDER]);
        break;
    }

    drmFreeDevices(devices, n);
    return render_node;
}

gbm_device* CPortalManager::createGBMDevice(drmDevice* dev) {
    char* renderNode = gbm_find_render_node(dev);

    if (!renderNode) {
        Debug::log(ERR, "[core] Couldn't find a render node");
        return nullptr;
    }

    Debug::log(TRACE, "[core] createGBMDevice: render node {}", renderNode);

    int fd = open(renderNode, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        Debug::log(ERR, "[core] couldn't open render node");
        free(renderNode);
        return NULL;
    }

    free(renderNode);
    return gbm_create_device(fd);
}

void CPortalManager::addTimer(std::chrono::milliseconds timeout, std::function<void()>&& callback) {
    Debug::log(TRACE, "[core] adding timer for {}ms", timeout.count());

    if (!m_sEventLoop.loop)
        return;

    // the loop only holds timers weakly, keep this one alive until it fires
    m_sEventLoop.timers.emplace_back(m_sEventLoop.loop->addTimer(timeout, [this, callback = std::move(callback)](ITimer& self) {
        std::erase_if(m_sEventLoop.timers, [&self](const auto& other) { return other.get() == &self; });
        callback();
    }));
}

void CPortalManager::addIdle(std::function<void()>&& callback) {
    if (m_sEventLoop.loop)
        m_sEventLoop.loop->addIdle(std::move(callback));
}

const SP<IEventLoop>& CPortalManager::eventLoop() const {
    return m_sEventLoop.loop;
}

void CPortalManager::releaseWayland() {
    m_vOutputs.clear();
    m_sWaylandConnection.icc.reset();
    m_sWaylandConnection.workspaceSource.reset();
    m_sWaylandConnection.linuxDmabufFeedback.reset();
    m_sWaylandConnection.linuxDmabuf.reset();
    m_sWaylandConnection.hyprlandToplevelMgr.reset();
    m_sWaylandConnection.xdgOutputManager.reset();
    m_sWaylandConnection.shm.reset();
    m_sWaylandConnection.registry.reset();

    if (!m_sWaylandConnection.display)
        return;

    wl_display_disconnect(m_sWaylandConnection.display);
    m_sWaylandConnection.display = nullptr;
}

void CPortalManager::terminate() {
    if (m_bTerminate)
        return;

    m_bTerminate = true;

    if (m_sEventLoop.loop)
        m_sEventLoop.loop->stop();
}
