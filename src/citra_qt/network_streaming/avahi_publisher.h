// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <string>
#include "common/common_types.h"

struct AvahiClient;
struct AvahiEntryGroup;
struct AvahiThreadedPoll;

namespace NetworkStreaming {

/// Advertises a TCP service over IPv4 mDNS/DNS-SD via avahi-client.
class AvahiPublisher {
public:
    AvahiPublisher();
    ~AvahiPublisher();

    AvahiPublisher(const AvahiPublisher&) = delete;
    AvahiPublisher& operator=(const AvahiPublisher&) = delete;

    /// Starts publishing `service_type` on `port`. Returns false if Avahi is unavailable.
    [[nodiscard]] bool Start(const std::string& service_type, u16 port);
    void Stop();

    /// Invoked from Avahi callbacks (while the poll thread already holds its internal lock).
    void OnClientStateChanged(AvahiClient* c, int state);
    void OnEntryGroupStateChanged(AvahiEntryGroup* g, int state);

private:
    void RegisterService();

    std::string service_type;
    std::string service_name;
    u16 port = 0;

    AvahiThreadedPoll* threaded_poll = nullptr;
    AvahiClient* client = nullptr;
    AvahiEntryGroup* group = nullptr;
};

} // namespace NetworkStreaming
