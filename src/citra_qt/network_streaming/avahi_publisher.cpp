// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <unistd.h>

#include <avahi-client/client.h>
#include <avahi-client/publish.h>
#include <avahi-common/alternative.h>
#include <avahi-common/error.h>
#include <avahi-common/malloc.h>
#include <avahi-common/thread-watch.h>

#include "citra_qt/network_streaming/avahi_publisher.h"
#include "common/logging/log.h"

namespace NetworkStreaming {

namespace {

std::string MakeServiceName() {
    char host[256] = "azahar";
    if (::gethostname(host, sizeof(host) - 1) != 0 || host[0] == '\0') {
        return "Azahar-azahar";
    }
    host[sizeof(host) - 1] = '\0';
    return std::string("Azahar-") + host;
}

void EntryGroupCallback(AvahiEntryGroup* group, AvahiEntryGroupState state, void* userdata) {
    auto* self = static_cast<AvahiPublisher*>(userdata);
    self->OnEntryGroupStateChanged(group, static_cast<int>(state));
}

void ClientCallback(AvahiClient* client, AvahiClientState state, void* userdata) {
    auto* self = static_cast<AvahiPublisher*>(userdata);
    self->OnClientStateChanged(client, static_cast<int>(state));
}

} // namespace

AvahiPublisher::AvahiPublisher() = default;

AvahiPublisher::~AvahiPublisher() {
    Stop();
}

void AvahiPublisher::OnClientStateChanged(AvahiClient* c, int state) {
    // avahi_client_new() may invoke this synchronously before returning to Start().
    // Never call avahi_threaded_poll_lock() inside callbacks (Avahi's mutex is non-recursive).
    client = c;
    switch (static_cast<AvahiClientState>(state)) {
    case AVAHI_CLIENT_S_RUNNING:
        RegisterService();
        break;
    case AVAHI_CLIENT_S_COLLISION:
    case AVAHI_CLIENT_S_REGISTERING:
        if (group) {
            avahi_entry_group_reset(group);
        }
        break;
    case AVAHI_CLIENT_FAILURE:
        LOG_ERROR(Frontend, "AvahiPublisher: client failure: {}",
                  avahi_strerror(avahi_client_errno(c)));
        break;
    default:
        break;
    }
}

void AvahiPublisher::OnEntryGroupStateChanged(AvahiEntryGroup* g, int state) {
    group = g;
    switch (static_cast<AvahiEntryGroupState>(state)) {
    case AVAHI_ENTRY_GROUP_ESTABLISHED:
        LOG_INFO(Frontend, "AvahiPublisher: service '{}' ({}) established on port {}", service_name,
                 service_type, port);
        break;
    case AVAHI_ENTRY_GROUP_COLLISION: {
        char* alt = avahi_alternative_service_name(service_name.c_str());
        if (alt) {
            service_name = alt;
            avahi_free(alt);
        }
        LOG_WARNING(Frontend, "AvahiPublisher: service name collision, retrying as '{}'",
                    service_name);
        RegisterService();
        break;
    }
    case AVAHI_ENTRY_GROUP_FAILURE:
        LOG_ERROR(Frontend, "AvahiPublisher: entry group failure: {}",
                  avahi_strerror(avahi_client_errno(avahi_entry_group_get_client(g))));
        break;
    default:
        break;
    }
}

void AvahiPublisher::RegisterService() {
    if (!client) {
        return;
    }
    if (!group) {
        group = avahi_entry_group_new(client, EntryGroupCallback, this);
        if (!group) {
            LOG_ERROR(Frontend, "AvahiPublisher: could not create entry group: {}",
                      avahi_strerror(avahi_client_errno(client)));
            return;
        }
    } else if (!avahi_entry_group_is_empty(group)) {
        avahi_entry_group_reset(group);
    }

    for (int attempt = 0; attempt < 8; ++attempt) {
        const int ret = avahi_entry_group_add_service(
            group, AVAHI_IF_UNSPEC, AVAHI_PROTO_INET, static_cast<AvahiPublishFlags>(0),
            service_name.c_str(), service_type.c_str(), nullptr, nullptr, port, nullptr);
        if (ret == AVAHI_ERR_COLLISION) {
            char* alt = avahi_alternative_service_name(service_name.c_str());
            if (!alt) {
                LOG_ERROR(Frontend, "AvahiPublisher: failed to generate alternative service name");
                return;
            }
            service_name = alt;
            avahi_free(alt);
            continue;
        }
        if (ret < 0) {
            LOG_ERROR(Frontend, "AvahiPublisher: could not add service: {}", avahi_strerror(ret));
            return;
        }
        const int commit_ret = avahi_entry_group_commit(group);
        if (commit_ret < 0) {
            LOG_ERROR(Frontend, "AvahiPublisher: could not commit entry group: {}",
                      avahi_strerror(commit_ret));
        }
        return;
    }

    LOG_ERROR(Frontend, "AvahiPublisher: exceeded collision retries for '{}'", service_name);
}

bool AvahiPublisher::Start(const std::string& service_type_, u16 port_) {
    if (threaded_poll) {
        return true;
    }
    service_type = service_type_;
    service_name = MakeServiceName();
    port = port_;

    threaded_poll = avahi_threaded_poll_new();
    if (!threaded_poll) {
        LOG_ERROR(Frontend, "AvahiPublisher: could not create threaded poll");
        return false;
    }

    // Create client BEFORE starting the threaded poll (no concurrent access, no lock needed).
    int error = 0;
    client = avahi_client_new(avahi_threaded_poll_get(threaded_poll),
                              static_cast<AvahiClientFlags>(0), ClientCallback, this, &error);
    if (!client) {
        LOG_ERROR(Frontend, "AvahiPublisher: could not create client: {}", avahi_strerror(error));
        if (group) {
            avahi_entry_group_free(group);
            group = nullptr;
        }
        avahi_threaded_poll_free(threaded_poll);
        threaded_poll = nullptr;
        return false;
    }

    if (avahi_threaded_poll_start(threaded_poll) < 0) {
        LOG_ERROR(Frontend, "AvahiPublisher: could not start threaded poll");
        if (group) {
            avahi_entry_group_free(group);
            group = nullptr;
        }
        avahi_client_free(client);
        client = nullptr;
        avahi_threaded_poll_free(threaded_poll);
        threaded_poll = nullptr;
        return false;
    }

    return true;
}

void AvahiPublisher::Stop() {
    if (!threaded_poll) {
        return;
    }
    // Stop threaded poll without holding the poll lock, then free all Avahi objects.
    avahi_threaded_poll_stop(threaded_poll);
    if (group) {
        avahi_entry_group_free(group);
        group = nullptr;
    }
    if (client) {
        avahi_client_free(client);
        client = nullptr;
    }
    avahi_threaded_poll_free(threaded_poll);
    threaded_poll = nullptr;
}

} // namespace NetworkStreaming
