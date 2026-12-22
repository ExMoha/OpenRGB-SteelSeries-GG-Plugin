/*---------------------------------------------------------*\
| SteelSeriesGameSense.h                                    |
|                                                           |
|   Sends 8-zone keyboard lighting through SteelSeries      |
|   Engine's local GameSense API.                           |
|                                                           |
|   xmo4                                        12 Nov 2026 |
|                                                           |
|   SPDX-License-Identifier: GPL-2.0-or-later               |
\*---------------------------------------------------------*/

#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "OpenRGBPluginInterface.h"

#define GAMESENSE_ZONE_COUNT        8

namespace httplib
{
    class Client;
}

class SteelSeriesGameSense
{
public:
    using CorePropsReader = std::function<std::string()>;

    SteelSeriesGameSense(OpenRGBPluginAPIInterface* api,
                         CorePropsReader props_reader = ReadCoreProps,
                         std::chrono::milliseconds io_timeout = std::chrono::seconds(5));
    ~SteelSeriesGameSense();

    /*-----------------------------------------------------*\
    | Queues colors for the worker thread (non-blocking).   |
    | Rapid updates coalesce to the latest frame.           |
    \*-----------------------------------------------------*/
    void        SendColors(const std::vector<RGBColor>& colors);

    /*-----------------------------------------------------*\
    | Hand lighting back to GG                              |
    \*-----------------------------------------------------*/
    void        Stop();

    /*-----------------------------------------------------*\
    | coreProps.json is in the shared ProgramData folder,   |
    | so only a 127.0.0.1 address is ever accepted from it. |
    \*-----------------------------------------------------*/
    static bool ParseLoopbackAddress(const std::string& core_props, int& port);
    static std::string ReadCoreProps();

private:
    enum class PostResult
    {
        Ok,
        Timeout,
        ConnectionError,
        HttpError
    };

    bool        Register();
    PostResult  Post(const char* uri, const std::string& body, std::string& error_detail);
    PostResult  SendColorEvent(const std::vector<RGBColor>& colors, std::string& error_detail);
    bool        DeliverColors(const std::vector<RGBColor>& colors);
    void        EnsureClient();
    void        ResetClient();
    void        WorkerThreadFunction();

    OpenRGBPluginAPIInterface*                          api;
    CorePropsReader                                     read_core_props;
    std::chrono::milliseconds                           io_timeout;

    /*-----------------------------------------------------*\
    | Shared state (mutex held only for state handoff,      |
    | never across network I/O)                             |
    \*-----------------------------------------------------*/
    std::mutex                                          mutex;
    std::condition_variable                             cv;
    std::vector<RGBColor>                               desired_colors;
    bool                                                active;
    bool                                                colors_dirty;
    bool                                                stop_pending;
    bool                                                running;

    /*-----------------------------------------------------*\
    | Worker-thread-only state                              |
    \*-----------------------------------------------------*/
    std::unique_ptr<httplib::Client>                    client;
    int                                                 port;
    unsigned int                                        event_value;
    bool                                                registered;
    bool                                                connection_logged_down;
    std::chrono::steady_clock::time_point               retry_after;
    std::chrono::seconds                                retry_delay;
    std::chrono::steady_clock::time_point               next_keepalive;

    std::thread                                         worker_thread;
};
