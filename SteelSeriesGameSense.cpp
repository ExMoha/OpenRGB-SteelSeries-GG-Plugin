/*---------------------------------------------------------*\
| SteelSeriesGameSense.cpp                                  |
|                                                           |
|   Sends 8-zone keyboard lighting through SteelSeries      |
|   Engine's local GameSense API.                           |
|                                                           |
|   xmo4                                        12 Nov 2026 |
|                                                           |
|   SPDX-License-Identifier: GPL-2.0-or-later               |
\*---------------------------------------------------------*/

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>

#include <nlohmann/json.hpp>

#include "httplib.h"
#include "LogManager.h"
#include "SteelSeriesGameSense.h"

#ifdef _WIN32
#include <shlobj.h>
#endif

using json = nlohmann::json;
using namespace std::chrono_literals;

#define GAMESENSE_GAME              "OPENRGB"
#define GAMESENSE_EVENT             "LIGHTING"
#define GAMESENSE_HOST              "127.0.0.1"
#define GAMESENSE_DEINIT_MS         60000
#define GAMESENSE_RETRY_INITIAL     1s
#define GAMESENSE_RETRY_MAX         5s
#define GAMESENSE_KEEPALIVE_PERIOD  1s
#define GAMESENSE_CONNECT_TIMEOUT_S 1
#define GAMESENSE_MAX_PROPS_SIZE    4096

#define GAMESENSE_LOG(level, ...)                                           \
    do                                                                      \
    {                                                                       \
        if(api != nullptr)                                                  \
        {                                                                   \
            api->LogEntry(__FILE__, __LINE__, level, __VA_ARGS__);          \
        }                                                                   \
    } while(0)

static const char* zone_names[GAMESENSE_ZONE_COUNT] =
{
    "one", "two", "three", "four", "five", "six", "seven", "eight"
};

std::string SteelSeriesGameSense::ReadCoreProps()
{
#ifdef _WIN32
    std::filesystem::path base_path;
    PWSTR                 known_path = nullptr;

    if(SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, KF_FLAG_DEFAULT, nullptr, &known_path)) && known_path != nullptr)
    {
        base_path = known_path;
        CoTaskMemFree(known_path);
    }
    else
    {
        if(known_path != nullptr)
        {
            CoTaskMemFree(known_path);
        }

        const char* program_data = std::getenv("PROGRAMDATA");

        if(program_data == nullptr)
        {
            return("");
        }

        base_path = program_data;
    }

    std::filesystem::path props_path = base_path / L"SteelSeries" / L"SteelSeries Engine 3" / L"coreProps.json";
    std::ifstream         file(props_path, std::ios::binary);

    if(!file.is_open())
    {
        return("");
    }

    std::string contents(GAMESENSE_MAX_PROPS_SIZE, '\0');

    file.read(&contents[0], GAMESENSE_MAX_PROPS_SIZE);
    contents.resize((size_t)file.gcount());
    return(contents);
#else
    /*-----------------------------------------------------*\
    | SteelSeries GG only exists on Windows                 |
    \*-----------------------------------------------------*/
    return("");
#endif
}

bool SteelSeriesGameSense::ParseLoopbackAddress(const std::string& core_props, int& port)
{
    json props = json::parse(core_props, nullptr, false);

    if(!props.is_object() || !props.contains("address") || !props["address"].is_string())
    {
        return(false);
    }

    const std::string address   = props["address"].get<std::string>();
    const std::string prefix    = GAMESENSE_HOST ":";

    if(address.compare(0, prefix.size(), prefix) != 0)
    {
        return(false);
    }

    const std::string port_str  = address.substr(prefix.size());

    if(port_str.empty() || port_str.size() > 5 || port_str[0] == '0' || port_str.find_first_not_of("0123456789") != std::string::npos)
    {
        return(false);
    }

    int value = std::stoi(port_str);

    if(value < 1 || value > 65535)
    {
        return(false);
    }

    port = value;
    return(true);
}

SteelSeriesGameSense::SteelSeriesGameSense(OpenRGBPluginAPIInterface* api_ptr, CorePropsReader props_reader, std::chrono::milliseconds io_timeout_ms)
{
    api                     = api_ptr;
    read_core_props         = props_reader ? std::move(props_reader) : CorePropsReader(ReadCoreProps);
    io_timeout              = (io_timeout_ms.count() > 0) ? io_timeout_ms : 5000ms;
    active                  = false;
    colors_dirty            = false;
    stop_pending            = false;
    running                 = true;

    port                    = 0;
    event_value             = 0;
    registered              = false;
    connection_logged_down  = false;
    retry_delay             = GAMESENSE_RETRY_INITIAL;

    worker_thread           = std::thread(&SteelSeriesGameSense::WorkerThreadFunction, this);
}

SteelSeriesGameSense::~SteelSeriesGameSense()
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        running      = false;
        stop_pending = stop_pending || active;
        active       = false;
        colors_dirty = false;
    }

    cv.notify_one();

    if(worker_thread.joinable())
    {
        worker_thread.join();
    }
}

void SteelSeriesGameSense::EnsureClient()
{
    if(client || port == 0)
    {
        return;
    }

    time_t io_sec  = (time_t)(io_timeout.count() / 1000);
    time_t io_usec = (time_t)((io_timeout.count() % 1000) * 1000);

    client = std::make_unique<httplib::Client>(GAMESENSE_HOST, port);
    client->set_keep_alive(true);
    client->set_connection_timeout(GAMESENSE_CONNECT_TIMEOUT_S, 0);
    client->set_read_timeout(io_sec, io_usec);
    client->set_write_timeout(io_sec, io_usec);
}

void SteelSeriesGameSense::ResetClient()
{
    client.reset();
}

SteelSeriesGameSense::PostResult SteelSeriesGameSense::Post(const char* uri, const std::string& body, std::string& error_detail)
{
    if(port == 0)
    {
        error_detail = "no port";
        return(PostResult::ConnectionError);
    }

    EnsureClient();

    httplib::Result result = client->Post(uri, body, "application/json");

    if(!result)
    {
        httplib::Error err = result.error();
        error_detail = httplib::to_string(err);
        ResetClient();

        if(err == httplib::Error::Read || err == httplib::Error::Write)
        {
            return(PostResult::Timeout);
        }

        return(PostResult::ConnectionError);
    }

    if(result->status != 200)
    {
        error_detail = "HTTP " + std::to_string(result->status);
        return(PostResult::HttpError);
    }

    return(PostResult::Ok);
}

bool SteelSeriesGameSense::Register()
{
    int new_port = 0;

    /*-----------------------------------------------------*\
    | Re-read every attempt: Engine picks a new port each   |
    | time it starts.                                       |
    \*-----------------------------------------------------*/
    if(!ParseLoopbackAddress(read_core_props(), new_port))
    {
        if(!connection_logged_down)
        {
            GAMESENSE_LOG(LL_WARNING, "[GameSense Plugin] Engine address unavailable in coreProps.json");
            connection_logged_down = true;
        }

        port       = 0;
        registered = false;
        ResetClient();
        return(false);
    }

    if(new_port != port)
    {
        port = new_port;
        ResetClient();
    }

    json metadata =
    {
        { "game",                         GAMESENSE_GAME      },
        { "game_display_name",            "OpenRGB"           },
        { "developer",                    "OpenRGB"           },
        { "deinitialize_timer_length_ms", GAMESENSE_DEINIT_MS }
    };

    json handlers = json::array();

    for(unsigned int zone_idx = 0; zone_idx < GAMESENSE_ZONE_COUNT; zone_idx++)
    {
        handlers.push_back(
        {
            { "device-type",       "rgb-8-zone"                   },
            { "zone",              zone_names[zone_idx]           },
            { "mode",              "context-color"                },
            { "context-frame-key", "z" + std::to_string(zone_idx) }
        });
    }

    json binding =
    {
        { "game",           GAMESENSE_GAME  },
        { "event",          GAMESENSE_EVENT },
        { "value_optional", true            },
        { "handlers",       handlers        }
    };

    std::string error_detail;

    if(Post("/game_metadata", metadata.dump(), error_detail) != PostResult::Ok ||
       Post("/bind_game_event", binding.dump(), error_detail) != PostResult::Ok)
    {
        if(!connection_logged_down)
        {
            GAMESENSE_LOG(LL_WARNING, "[GameSense Plugin] Failed to register with Engine at %s:%d (%s)", GAMESENSE_HOST, port, error_detail.c_str());
            connection_logged_down = true;
        }

        registered = false;
        return(false);
    }

    GAMESENSE_LOG(LL_INFO, "[GameSense Plugin] Registered with Engine at %s:%d", GAMESENSE_HOST, port);

    registered             = true;
    connection_logged_down = false;
    return(true);
}

SteelSeriesGameSense::PostResult SteelSeriesGameSense::SendColorEvent(const std::vector<RGBColor>& colors, std::string& error_detail)
{
    json frame = json::object();

    for(unsigned int zone_idx = 0; zone_idx < GAMESENSE_ZONE_COUNT && zone_idx < colors.size(); zone_idx++)
    {
        frame["z" + std::to_string(zone_idx)] =
        {
            { "red",   RGBGetRValue(colors[zone_idx]) },
            { "green", RGBGetGValue(colors[zone_idx]) },
            { "blue",  RGBGetBValue(colors[zone_idx]) }
        };
    }

    /*-----------------------------------------------------*\
    | Value changes every event so Engine re-renders it.    |
    \*-----------------------------------------------------*/
    event_value = (event_value % 100000) + 1;

    json event =
    {
        { "game",  GAMESENSE_GAME  },
        { "event", GAMESENSE_EVENT },
        { "data",  { { "value", event_value }, { "frame", frame } } }
    };

    return(Post("/game_event", event.dump(), error_detail));
}

bool SteelSeriesGameSense::DeliverColors(const std::vector<RGBColor>& colors)
{
    std::string error_detail;

    if(registered)
    {
        auto       start = std::chrono::steady_clock::now();
        PostResult res   = SendColorEvent(colors, error_detail);

        if(res == PostResult::Ok)
        {
            connection_logged_down = false;
            return(true);
        }

        auto elapsed = std::chrono::steady_clock::now() - start;

        /*-------------------------------------------------*\
        | A fast failure (stale keep-alive socket or brief  |
        | HTTP error) is worth one immediate retry on a     |
        | fresh socket. If we already waited out the I/O    |
        | timeout, Engine is slow (e.g. high CPU): do not   |
        | pile on another request or re-register (which     |
        | resets the bound handler back to GG).             |
        \*-------------------------------------------------*/
        if(res != PostResult::Timeout || elapsed < (io_timeout / 2))
        {
            ResetClient();
            res = SendColorEvent(colors, error_detail);

            if(res == PostResult::Ok)
            {
                connection_logged_down = false;
                return(true);
            }
        }

        if(res == PostResult::Timeout)
        {
            int current_port = 0;

            if(ParseLoopbackAddress(read_core_props(), current_port) && current_port == port)
            {
                if(!connection_logged_down)
                {
                    GAMESENSE_LOG(LL_WARNING, "[GameSense Plugin] GameSense event timed out (%s), keeping registration", error_detail.c_str());
                    connection_logged_down = true;
                }

                return(false);
            }
        }

        if(!connection_logged_down)
        {
            GAMESENSE_LOG(LL_WARNING, "[GameSense Plugin] GameSense event failed (%s), re-registering", error_detail.c_str());
            connection_logged_down = true;
        }

        registered = false;
    }

    if(!Register())
    {
        return(false);
    }

    PostResult post_reg_res = SendColorEvent(colors, error_detail);

    if(post_reg_res != PostResult::Ok)
    {
        if(!connection_logged_down)
        {
            GAMESENSE_LOG(LL_WARNING, "[GameSense Plugin] GameSense event failed after register (%s)", error_detail.c_str());
            connection_logged_down = true;
        }

        if(post_reg_res != PostResult::Timeout)
        {
            registered = false;
        }

        return(false);
    }

    connection_logged_down = false;
    return(true);
}

void SteelSeriesGameSense::SendColors(const std::vector<RGBColor>& colors)
{
    {
        std::lock_guard<std::mutex> lock(mutex);

        /*-------------------------------------------------*\
        | Mode/brightness changes re-signal unchanged       |
        | colors; the keepalive already re-sends them.      |
        \*-------------------------------------------------*/
        if(active && !stop_pending && colors == desired_colors)
        {
            return;
        }

        desired_colors  = colors;
        active          = true;
        stop_pending    = false;
        colors_dirty    = true;
    }

    cv.notify_one();
}

void SteelSeriesGameSense::Stop()
{
    {
        std::lock_guard<std::mutex> lock(mutex);

        if(!active && !stop_pending)
        {
            return;
        }

        active          = false;
        colors_dirty    = false;
        stop_pending    = true;
    }

    cv.notify_one();
}

void SteelSeriesGameSense::WorkerThreadFunction()
{
    for(;;)
    {
        bool                  do_stop        = false;
        bool                  do_send        = false;
        bool                  is_shutdown    = false;
        std::vector<RGBColor> colors_to_send;

        {
            std::unique_lock<std::mutex> lock(mutex);

            auto now = std::chrono::steady_clock::now();

            if(!running)
            {
                is_shutdown  = true;
                do_stop      = stop_pending;
                stop_pending = false;
            }
            else if(stop_pending)
            {
                do_stop      = true;
                stop_pending = false;
            }
            else if(active && colors_dirty && now >= retry_after)
            {
                do_send        = true;
                colors_dirty   = false;
                colors_to_send = desired_colors;
            }
            else if(active)
            {
                auto wake_at = std::max(next_keepalive, retry_after);

                if(now >= wake_at)
                {
                    do_send        = true;
                    colors_dirty   = false;
                    colors_to_send = desired_colors;
                }
            }

            if(!is_shutdown && !do_stop && !do_send)
            {
                if(!active)
                {
                    cv.wait(lock, [this]
                    {
                        return(!running || stop_pending || (active && colors_dirty));
                    });
                }
                else
                {
                    auto wake_at     = std::max(next_keepalive, retry_after);
                    bool backing_off = (now < retry_after);

                    cv.wait_until(lock, wake_at, [this, backing_off]
                    {
                        return(!running || stop_pending || (active && colors_dirty && !backing_off));
                    });
                }

                continue;
            }
        }

        if(do_stop)
        {
            if(registered)
            {
                std::string error_detail;

                if(Post("/stop_game", json({ { "game", GAMESENSE_GAME } }).dump(), error_detail) == PostResult::Ok)
                {
                    GAMESENSE_LOG(LL_INFO, "[GameSense Plugin] Handed lighting control back to SteelSeries GG");
                }
                else
                {
                    GAMESENSE_LOG(LL_WARNING, "[GameSense Plugin] Failed to stop GameSense session (%s)", error_detail.c_str());
                }
            }
        }

        if(is_shutdown)
        {
            break;
        }

        if(do_send)
        {
            /*---------------------------------------------*\
            | Re-send colors on keepalive rather than a     |
            | bare heartbeat: it keeps the event alive and  |
            | undoes Prism loading its own profile over     |
            | ours.                                         |
            \*---------------------------------------------*/
            if(DeliverColors(colors_to_send))
            {
                retry_delay    = GAMESENSE_RETRY_INITIAL;
                retry_after    = std::chrono::steady_clock::time_point{};
                next_keepalive = std::chrono::steady_clock::now() + GAMESENSE_KEEPALIVE_PERIOD;
            }
            else
            {
                retry_after    = std::chrono::steady_clock::now() + retry_delay;
                next_keepalive = retry_after;
                retry_delay    = std::min(retry_delay * 2, GAMESENSE_RETRY_MAX);
            }
        }
    }
}
