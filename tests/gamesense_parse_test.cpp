// Self-check for SteelSeriesGameSense: coreProps.json trust boundary + async client lifecycle.
// Build: tests\run-tests.bat
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "httplib.h"
#include "SteelSeriesGameSense.h"

using json = nlohmann::json;
using namespace std::chrono_literals;

static void TestParseLoopbackAddress()
{
    int port = 0;

    assert(SteelSeriesGameSense::ParseLoopbackAddress(R"({"encryptedAddress":"127.0.0.1:54723","address":"127.0.0.1:54705"})", port));
    assert(port == 54705);

    const char* rejected[] =
    {
        R"({"address":"192.168.1.5:54705"})",       // non-loopback host
        R"({"address":"127.0.0.1.evil.com:80"})",   // prefix trick
        R"({"address":"127.0.0.1:"})",              // empty port
        R"({"address":"127.0.0.1:0"})",             // port out of range
        R"({"address":"127.0.0.1:00080"})",         // leading zero
        R"({"address":"127.0.0.1:65536"})",
        R"({"address":"127.0.0.1:123456"})",
        R"({"address":"127.0.0.1:80/x"})",          // path injection
        R"({"address":"127.0.0.1:-1"})",
        R"({"address":5})",                         // wrong type
        R"({})",
        R"(not json)",
        "",
    };

    for(const char* props : rejected)
    {
        assert(!SteelSeriesGameSense::ParseLoopbackAddress(props, port));
    }
}

static void TestClientLifecycleAndRecovery()
{
    httplib::Server         server;
    std::mutex              srv_mutex;
    std::condition_variable srv_cv;
    int                     metadata_count  = 0;
    int                     bind_count      = 0;
    int                     event_count     = 0;
    int                     stop_count      = 0;
    int                     fail_next_event = 0;
    int                     slow_next_event = 0;
    json                    last_frame;

    server.Post("/game_metadata", [&](const httplib::Request&, httplib::Response& res)
    {
        std::lock_guard<std::mutex> lock(srv_mutex);
        metadata_count++;
        res.set_content("{}", "application/json");
    });

    server.Post("/bind_game_event", [&](const httplib::Request&, httplib::Response& res)
    {
        std::lock_guard<std::mutex> lock(srv_mutex);
        bind_count++;
        res.set_content("{}", "application/json");
    });

    server.Post("/game_event", [&](const httplib::Request& req, httplib::Response& res)
    {
        bool should_delay = false;
        {
            std::lock_guard<std::mutex> lock(srv_mutex);

            if(slow_next_event > 0)
            {
                slow_next_event--;
                should_delay = true;
            }
            else if(fail_next_event > 0)
            {
                fail_next_event--;
                res.status = 500;
                return;
            }
        }

        if(should_delay)
        {
            std::this_thread::sleep_for(350ms);
        }

        std::lock_guard<std::mutex> lock(srv_mutex);
        event_count++;
        json body = json::parse(req.body, nullptr, false);
        if(body.contains("data") && body["data"].contains("frame"))
        {
            last_frame = body["data"]["frame"];
        }
        res.set_content("{}", "application/json");
        srv_cv.notify_all();
    });

    server.Post("/stop_game", [&](const httplib::Request&, httplib::Response& res)
    {
        std::lock_guard<std::mutex> lock(srv_mutex);
        stop_count++;
        res.set_content("{}", "application/json");
        srv_cv.notify_all();
    });

    int port = server.bind_to_any_port("127.0.0.1");
    assert(port > 0);

    std::thread server_thread([&] { server.listen_after_bind(); });

    std::string props_json = std::string(R"({"address":"127.0.0.1:)") + std::to_string(port) + R"("})";

    {
        SteelSeriesGameSense gs(nullptr, [=] { return props_json; }, 200ms);

        std::vector<RGBColor> red(GAMESENSE_ZONE_COUNT, ToRGBColor(255, 0, 0));
        gs.SendColors(red);

        // Wait for initial registration + color event
        {
            std::unique_lock<std::mutex> lock(srv_mutex);
            assert(srv_cv.wait_for(lock, 3s, [&] { return event_count >= 1; }));
            assert(metadata_count == 1);
            assert(bind_count == 1);
            assert(last_frame["z0"]["red"] == 255);
            assert(last_frame["z0"]["green"] == 0);
        }

        // Simulate a single transient 500 error: should retry on fresh socket WITHOUT re-registering
        {
            std::lock_guard<std::mutex> lock(srv_mutex);
            fail_next_event = 1;
        }

        int prev_events = 0;
        {
            std::lock_guard<std::mutex> lock(srv_mutex);
            prev_events = event_count;
        }

        std::vector<RGBColor> blue(GAMESENSE_ZONE_COUNT, ToRGBColor(0, 0, 255));
        gs.SendColors(blue);

        {
            std::unique_lock<std::mutex> lock(srv_mutex);
            assert(srv_cv.wait_for(lock, 3s, [&] { return event_count > prev_events; }));
            assert(metadata_count == 1);
            assert(bind_count == 1);
            assert(last_frame["z0"]["blue"] == 255);
        }

        // Simulate a slow Engine (read timeout): should keep registration and NOT re-register
        {
            std::lock_guard<std::mutex> lock(srv_mutex);
            slow_next_event = 1;
            prev_events     = event_count;
        }

        std::vector<RGBColor> green(GAMESENSE_ZONE_COUNT, ToRGBColor(0, 255, 0));
        gs.SendColors(green);

        // Wait for the delayed request + retry keepalive to succeed without re-registering
        {
            std::unique_lock<std::mutex> lock(srv_mutex);
            assert(srv_cv.wait_for(lock, 4s, [&] { return event_count >= prev_events + 2; }));
            assert(metadata_count == 1);
            assert(bind_count == 1);
            assert(last_frame["z0"]["green"] == 255);
        }

        // Simulate persistent HTTP 500 (e.g. lost registration): SHOULD re-register
        {
            std::lock_guard<std::mutex> lock(srv_mutex);
            fail_next_event = 2;
            prev_events     = event_count;
        }

        std::vector<RGBColor> white(GAMESENSE_ZONE_COUNT, ToRGBColor(255, 255, 255));
        gs.SendColors(white);

        {
            std::unique_lock<std::mutex> lock(srv_mutex);
            assert(srv_cv.wait_for(lock, 4s, [&] { return event_count > prev_events; }));
            assert(metadata_count == 2);
            assert(bind_count == 2);
            assert(last_frame["z0"]["red"] == 255);
            assert(last_frame["z0"]["blue"] == 255);
        }

        // Stop should send /stop_game promptly
        gs.Stop();
        {
            std::unique_lock<std::mutex> lock(srv_mutex);
            assert(srv_cv.wait_for(lock, 2s, [&] { return stop_count >= 1; }));
        }
    }

    auto shutdown_start = std::chrono::steady_clock::now();
    {
        SteelSeriesGameSense gs(nullptr, [=] { return props_json; });
        gs.SendColors(std::vector<RGBColor>(GAMESENSE_ZONE_COUNT, ToRGBColor(0, 255, 0)));
    }
    auto shutdown_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - shutdown_start).count();
    assert(shutdown_ms < 1000);

    server.stop();
    server_thread.join();
}

int main()
{
    TestParseLoopbackAddress();
    TestClientLifecycleAndRecovery();

    std::puts("gamesense_parse_test: all passed");
    return 0;
}
