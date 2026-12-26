#include "app/IssueReport.h"

#include "app/ProcessRun.h"
#include "librador.h"
#include "platform/paths.h"

#include <SDL3/SDL.h>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <random>
#include <stdexcept>

#ifndef _WIN32
#include <sys/utsname.h>
#endif

namespace
{

// The issue server: a write-only folder on updates.espotek.com (its nginx
// takes a PUT with this key and nothing else; reading reports needs another
// key, kept off the app). The key is in every build of an open-source app,
// so it only keeps casual traffic out; the server caps sizes and rates.
constexpr const char* kIssueUrl = "https://updates.espotek.com/labrador-issues/";
// Generated 2026-12-04 for updates.espotek.com's /labrador-issues/ folder (its nginx
// config holds the same value).
constexpr const char* kIssueUploadKey = "65eb0f05cd8d51159cd5354375451623b9e433645f3cf9b2";

std::string json_escape(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (const unsigned char c : s)
    {
        switch (c)
        {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20)
            {
                char buf[8];
                snprintf(buf, sizeof buf, "\\u%04x", c);
                out += buf;
            }
            else
                out += (char)c;
        }
    }
    return out;
}

std::string base64(const unsigned char* data, size_t n)
{
    static const char* abc = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((n + 2) / 3 * 4);
    for (size_t i = 0; i < n; i += 3)
    {
        const unsigned v = (unsigned)data[i] << 16 | (i + 1 < n ? (unsigned)data[i + 1] << 8 : 0)
            | (i + 2 < n ? data[i + 2] : 0);
        out += abc[v >> 18 & 63];
        out += abc[v >> 12 & 63];
        out += i + 1 < n ? abc[v >> 6 & 63] : '=';
        out += i + 2 < n ? abc[v & 63] : '=';
    }
    return out;
}

// Little-endian int16 millivolts, base64: half a second at 500 kS/s is about
// 330 KB a channel.
std::string samples_field(const std::vector<int16_t>& mv)
{
    std::vector<unsigned char> bytes(mv.size() * 2);
    for (size_t i = 0; i < mv.size(); i++)
    {
        bytes[2 * i] = (unsigned char)(mv[i] & 0xff);
        bytes[2 * i + 1] = (unsigned char)((uint16_t)mv[i] >> 8);
    }
    return base64(bytes.data(), bytes.size());
}

// The board's firmware as the report's fields: the version and variant it
// reported at connect. When there is none to give (no board, or librador
// could not read it) they are null, and a failed read's code is added.
std::string firmware_fields(bool connected, int error, int version, int variant)
{
    if (connected && error == 0)
        return "\"firmware_version\": " + std::to_string(version) + ", \"firmware_variant\": "
            + std::to_string(variant);
    std::string fields = "\"firmware_version\": null, \"firmware_variant\": null";
    if (connected)
        fields += ", \"firmware_read_error\": " + std::to_string(error);
    return fields;
}

std::string os_description()
{
    std::string os = SDL_GetPlatform();
#ifndef _WIN32
    struct utsname u;
    if (uname(&u) == 0)
        os += std::string(" (") + u.sysname + " " + u.release + ", " + u.machine + ")";
#endif
    return os;
}

std::vector<int16_t> last_half_second(int channel, double sps)
{
    const int n = (int)(sps * 0.5);
    std::vector<double>* volts = librador_get_analog_data(channel, 0.5, n, 0, 0);
    std::vector<int16_t> mv;
    if (!volts)
        return mv;
    mv.reserve(volts->size());
    for (const double v : *volts)
        mv.push_back((int16_t)std::lround(v * 1000.0));
    return mv;
}

} // namespace

IssueReporter::~IssueReporter()
{
    if (m_worker.joinable())
        m_worker.join();
}

IssueReporter::Snapshot IssueReporter::takeSnapshot(const std::string& description,
    const std::string& contact, bool include_signal_buffers)
{
    Snapshot s;
    std::random_device rd;
    char id[32];
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    char stamp[32];
    std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &utc);
    snprintf(id, sizeof id, "%s-%08x", stamp, (unsigned)rd());
    s.id = id;
    std::strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%SZ", &utc);
    s.created_utc = stamp;
    s.description = description;
    s.contact = contact;
    s.log = m_log_source ? m_log_source() : std::string();
    s.connected = librador_is_connected();
    if (s.connected)
    {
        uint16_t version = 0;
        uint8_t variant = 0;
        s.firmware_error = librador_get_device_firmware(&version, &variant);
        s.firmware_version = version;
        s.firmware_variant = variant;
        s.transport = librador_get_active_transport();
        char where[256];
        librador_get_usb_location(where, sizeof where);
        s.usb_location = where;
        librador_get_frame_stats(&s.frames_ok, &s.frames_bad, &s.frames_dropped, &s.frames_unvalidated);
    }
    s.rate_tier = librador_get_rate_tier();
    s.samples_per_second = librador_get_samples_per_second();
    if (include_signal_buffers && s.connected && s.samples_per_second > 0)
    {
        s.ch1_mv = last_half_second(1, s.samples_per_second);
        s.ch2_mv = last_half_second(2, s.samples_per_second);
    }
    return s;
}

void IssueReporter::submit(const std::string& description, const std::string& contact,
    bool include_signal_buffers)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state == State::Collecting || m_state == State::Sending)
            return;
        m_state = State::Collecting;
        m_report_id.clear();
        m_error.clear();
    }
    if (m_worker.joinable())
        m_worker.join();
    Snapshot snapshot = takeSnapshot(description, contact, include_signal_buffers);
    m_worker = std::thread(&IssueReporter::run, this, std::move(snapshot));
}

IssueReporter::State IssueReporter::state() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_state;
}

std::string IssueReporter::reportId() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_report_id;
}

std::string IssueReporter::error() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_error;
}

void IssueReporter::reset()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_state == State::Sent || m_state == State::Failed)
        m_state = State::Idle;
}

std::vector<std::string> IssueReporter::contentsSummary(bool include_signal_buffers)
{
    std::vector<std::string> lines = {
        "Your description (and contact address, if you gave one)",
        "App version, firmware version and operating system",
        "USB transport, rate tier and whether the board is behind a USB hub",
        "Stream counters: good, corrupt and lost USB frames",
        "Recent log messages",
    };
    if (include_signal_buffers)
        lines.push_back("The last half second of each scope channel's samples");
    return lines;
}

void IssueReporter::finish(State state, const std::string& id, const std::string& error)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_state = state;
    m_report_id = id;
    m_error = error;
}

void IssueReporter::run(Snapshot s)
{
#ifdef __ANDROID__
    // No curl on Android; the upload needs its own HTTP path there.
    finish(State::Failed, "", "Sending problem reports from the Android app is not supported yet.");
#else
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_state = State::Sending;
    }
    const std::string body_path = getPrefPath() + "issue-" + s.id + ".json";
    const std::string log_path = getPrefPath() + "issue-" + s.id + ".log";
    try
    {
        {
            std::ofstream f(body_path, std::ios::binary);
            if (!f)
                throw std::runtime_error("could not write " + body_path);
            f << "{\n"
              << "  \"schema\": 1,\n"
              << "  \"id\": \"" << s.id << "\",\n"
              << "  \"created_utc\": \"" << s.created_utc << "\",\n"
              << "  \"description\": \"" << json_escape(s.description) << "\",\n"
              << "  \"contact\": \"" << json_escape(s.contact) << "\",\n"
              << "  \"app\": {\"version\": \"" << LABRADOR_VERSION << "\", \"git_sha\": \"" << LABRADOR_GIT_SHA
              << "\", \"os\": \"" << json_escape(os_description()) << "\"},\n"
              << "  \"board\": {\"connected\": " << (s.connected ? "true" : "false")
              << ", " << firmware_fields(s.connected, s.firmware_error, s.firmware_version, s.firmware_variant)
              << ", \"transport\": " << s.transport << ", \"rate_tier\": " << s.rate_tier
              << ", \"samples_per_second\": " << s.samples_per_second << ", \"usb_location\": \""
              << json_escape(s.usb_location) << "\"},\n"
              << "  \"frames\": {\"ok\": " << s.frames_ok << ", \"bad_checksum\": " << s.frames_bad
              << ", \"dropped\": " << s.frames_dropped << ", \"unvalidated\": " << s.frames_unvalidated << "},\n"
              << "  \"samples\": {\"encoding\": \"int16 millivolts, little-endian, base64\", \"ch1\": \""
              << samples_field(s.ch1_mv) << "\", \"ch2\": \"" << samples_field(s.ch2_mv) << "\"},\n"
              << "  \"log\": \"" << json_escape(s.log) << "\"\n"
              << "}\n";
            if (!f)
                throw std::runtime_error("could not write " + body_path);
        }
        const process_run::Result r = process_run::run(process_run::curl(),
            {"-fsS", "--connect-timeout", "10", "--max-time", "120", "-X", "PUT", "-H",
                std::string("X-Api-Key: ") + kIssueUploadKey, "-H", "Content-Type: application/json",
                "--data-binary", "@" + body_path, std::string(kIssueUrl) + s.id + ".json"},
            log_path);
        std::remove(body_path.c_str());
        std::remove(log_path.c_str());
        if (r.code != 0)
            throw std::runtime_error("the upload failed (curl " + std::to_string(r.code) + "): "
                + process_run::tail(r.output));
        finish(State::Sent, s.id, "");
    }
    catch (const std::exception& e)
    {
        std::remove(body_path.c_str());
        std::remove(log_path.c_str());
        finish(State::Failed, "", e.what());
    }
#endif
}
