#include "private/can_port.hpp"

#include <algorithm>
#include <atomic>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace med9::link_private {
namespace {

[[nodiscard]] const LinkHost* route(const std::vector<HostEntry>& entries, std::string_view id) {
    const HostEntry* fallback = nullptr;
    for (const HostEntry& entry : entries) {
        if (entry.prefix.empty()) {
            fallback = &entry;
        } else if (id.starts_with(entry.prefix)) {
            return &entry.host;
        }
    }
    return fallback != nullptr ? &fallback->host : nullptr;
}

[[nodiscard]] HostOpenResult open_on(
    const LinkHost& host,
    std::string_view id,
    const std::atomic<bool>* cancel) {
    if (host.open_cancellable) {
        return host.open_cancellable(id, cancel);
    }
    if (host.open) {
        return host.open(id);
    }
    return HostOpenResult{};
}

} // namespace

LinkHost make_multi_host(std::vector<HostEntry> entries) {
    LinkHost out;
    out.probe = [entries]() {
        HostProbe merged;
        bool auto_ready = false;
        for (const HostEntry& entry : entries) {
            if (!entry.host.probe) {
                continue;
            }
            HostProbe one = entry.host.probe();
            for (CableChoice& choice : one.choices) {
                auto_ready = auto_ready || (choice.ready && !choice.manual_only);
                merged.choices.push_back(std::move(choice));
            }
            // Surface the first reported problem (e.g. a blocked OpenPort driver), else keep
            // the first hint on how to get connected.
            const bool is_issue = one.health != LinkHealth::Searching && one.health != LinkHealth::Connected;
            if (is_issue && merged.health == LinkHealth::Searching) {
                merged.health = one.health;
                merged.guidance = std::move(one.guidance);
            } else if (merged.guidance.empty()) {
                merged.guidance = std::move(one.guidance);
            }
        }
        if (auto_ready) {
            // A usable interface outranks a problem with another one.
            merged.health = LinkHealth::Searching;
            merged.guidance.clear();
        }
        return merged;
    };
    out.open_cancellable = [entries](std::string_view id, const std::atomic<bool>* cancel) {
        const LinkHost* host = route(entries, id);
        return host != nullptr ? open_on(*host, id, cancel) : HostOpenResult{};
    };
    out.on_select = [entries](std::string_view id) {
        const LinkHost* host = route(entries, id);
        if (host != nullptr && host->on_select) {
            host->on_select(id);
        }
    };
    return out;
}

LinkHost make_default_host() {
    std::vector<HostEntry> entries;
#if MED9_HAS_OPENPORT2
    entries.push_back(HostEntry{"", make_openport_host()});
#endif
    entries.push_back(HostEntry{"wican-", make_wican_host()});
    entries.push_back(HostEntry{"j2534:", make_j2534_host()});
    return make_multi_host(std::move(entries));
}

} // namespace med9::link_private
