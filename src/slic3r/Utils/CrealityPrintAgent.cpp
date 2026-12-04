#include "CrealityPrintAgent.hpp"
#include "CrealityPrint.hpp"
#include "MoonrakerPrinterAgent.hpp"
#include "IPrinterAgent.hpp"
#include "NetworkAgentFactory.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/DeviceCore/DevDefs.h"
#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/DeviceCore/DevConfigUtil.h"

#include <boost/beast/core/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/beast/websocket/stream.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/core/stream_traits.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/websocket/rfc6455.hpp>
#include <boost/log/trivial.hpp>
#include <boost/filesystem.hpp>
#include "libslic3r/Config.hpp"
#include <cstdint>
#include <exception>
#include <libslic3r/Preset.hpp>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/asio/connect.hpp>
#include <boost/asio/ip/tcp.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <map>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace beast     = boost::beast;
namespace websocket = beast::websocket;
namespace net       = boost::asio;
using tcp           = boost::asio::ip::tcp;

using json = nlohmann::json;

namespace Slic3r {
namespace {

constexpr const char* CrealityPrintAgent_VERSION = "0.1.0";
// An idle K2 pushes status every ~5 s. A shorter read deadline expires between pushes,
// and beast retires the stream after its first timeout, so the reader would reconnect
// (and reset the AMS state) continuously.
constexpr int telemetry_read_timeout_seconds           = 10;
constexpr unsigned int telemetry_silence_timeout_limit = 2;
constexpr auto telemetry_dispatch_interval             = std::chrono::seconds(1);
constexpr auto telemetry_read_deadline                 = std::chrono::seconds(telemetry_read_timeout_seconds);

struct MaterialCacheEntry
{
    K2MaterialCacheBinding binding;
    std::vector<K2Material> materials;
};

std::mutex material_cache_mutex;
std::map<std::string, MaterialCacheEntry> material_cache;
std::map<std::string, K2MaterialCacheBinding> active_material_cache_connections;

bool material_cache_bindings_match(const K2MaterialCacheBinding& lhs, const K2MaterialCacheBinding& rhs)
{
    return lhs.endpoint == rhs.endpoint && lhs.dev_id == rhs.dev_id && lhs.connection_generation == rhs.connection_generation &&
           lhs.connection_epoch == rhs.connection_epoch;
}

std::string to_lower(std::string s)
{
    for (auto& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Lower-case words of a preset name with the "@scope" suffix dropped:
// "Generic PLA Matte @Creality K2-all" -> {"generic", "pla", "matte"}.
std::vector<std::string> name_words(const std::string& name)
{
    std::vector<std::string> words;
    std::string word;
    for (char c : name.substr(0, name.find('@'))) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            word += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        } else if (!word.empty()) {
            words.push_back(word);
            word.clear();
        }
    }
    if (!word.empty())
        words.push_back(word);
    return words;
}

// Convert a K2 telemetry value to float. Numbers pass through directly; numeric
// strings are parsed via std::stof; anything else yields no value so the caller
// simply skips the field.
static std::optional<float> k2_to_float(const nlohmann::json& value)
{
    if (value.is_number())
        return value.get<float>();
    if (value.is_string()) {
        try {
            return std::stof(value.get<std::string>());
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

bool is_k2_material_id(const std::string& material_id)
{
    constexpr const char* k2_material_prefix = "k2material:";
    return material_id.rfind(k2_material_prefix, 0) == 0;
}

bool is_persisted_k2_material_id(const std::string& material_id)
{
    constexpr const char* k2_material_prefix = "k2material:";
    return is_k2_material_id(material_id) && material_id.size() > std::char_traits<char>::length(k2_material_prefix);
}

void append_hex_k2_material_identity_field(std::string& encoded, const std::string& value)
{
    static constexpr char hexadecimal[] = "0123456789abcdef";
    for (const unsigned char byte : value) {
        encoded += hexadecimal[byte >> 4];
        encoded += hexadecimal[byte & 0x0f];
    }
}

bool cfs_slot_metadata_matches(const CrealityPrintAgent::CFSSlotMaterialCacheEntry& cached_material, const CrealityPrintAgent::CFSSlot& slot)
{
    return cached_material.vendor == slot.vendor && cached_material.name == slot.brand_name && cached_material.type == slot.filament_type;
}

std::string match_exact_local_filament_preset(const PresetCollection& filaments,
                                              const std::string& vendor,
                                              const std::string& brand_name,
                                              const std::string& base_type)
{
    if (vendor.empty() || brand_name.empty() || base_type.empty())
        return {};

    auto lower = [](std::string value) {
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return std::tolower(c); });
        return value;
    };

    const std::string vendor_key  = lower(vendor);
    const std::string name_key    = lower(brand_name);
    const std::string type_key    = lower(base_type);
    const Preset* full_name_match = nullptr;
    const Preset* base_name_match = nullptr;
    const Preset* alias_match     = nullptr;
    auto preset_base_name         = [](const Preset& preset) {
        const size_t pos = preset.name.find('@');
        return pos == std::string::npos ? preset.name : preset.name.substr(0, pos > 0 ? pos - 1 : 0);
    };
    auto prefer = [](const Preset* current, const Preset* candidate) {
        return current == nullptr || (current->is_user() && !candidate->is_user()) ||
               (current->is_user() == candidate->is_user() && candidate->setting_id < current->setting_id);
    };
    for (const auto& preset : filaments.get_presets()) {
        if (filaments.get_preset_base(preset) != &preset || lower(preset.config.get_filament_vendor()) != vendor_key ||
            lower(preset.config.get_filament_type()) != type_key)
            continue;

        if (lower(preset.name) == name_key) {
            if (prefer(full_name_match, &preset))
                full_name_match = &preset;
        } else if (lower(preset_base_name(preset)) == name_key) {
            if (prefer(base_name_match, &preset))
                base_name_match = &preset;
        } else if (lower(preset.alias) == name_key && prefer(alias_match, &preset)) {
            alias_match = &preset;
        }
    }

    const Preset* match = full_name_match != nullptr ? full_name_match : (base_name_match != nullptr ? base_name_match : alias_match);
    return match != nullptr ? match->setting_id : std::string();
}
} // namespace

// Score visible compatible filament presets against the CFS spool metadata and
// return the best-matching unique setting_id. Legacy slots without a metadata
// match retain the filament_id type fallback for compatibility.
//
// Step 1 - exact persisted identity: when the CFS reports a non-empty vendor,
// material name and base type, prefer a preset whose filament_vendor config
// equals the CFS vendor AND whose Preset::name equals the CFS material name
// (both case-insensitive), with the same filament_type gate. The K2 protocol
// persists vendor/name/type per slot, so this is the strongest signal we have;
// it runs before any fuzzy scoring.
//
// Step 2 - fuzzy scoring (unchanged fallback):
//   +20  preset name contains brand_name as a substring
//        (e.g. "Hyper PLA" in "Hyper PLA @Creality K2 0.4 nozzle")
//   +10  the preset belongs to the spool's vendor - by its owning VendorProfile OR by
//        its name. The profile test is what finds the vendor's own generics, which are
//        named "Generic <material> @<scope>" and do not repeat the vendor; the name test
//        still finds a third party filament shipped inside that vendor's bundle, which
//        carries the bundle owner's profile but names its real brand.
//    -5  per word of the preset name the spool never mentioned ("generic" excepted -
//        it marks the unbranded base product rather than a qualifier), so the least
//        specific preset that still explains the spool wins. Without it a spool
//        reporting only "PLA" scores "Generic PLA High Speed" and "Generic PLA Matte"
//        exactly as high as "Generic PLA"; those are three products with three
//        filament_ids, so whichever sorted first won and the printer got the wrong
//        one. Applied after the score gate, so it only reorders genuine matches.
//   Tiebreak: prefer the SYSTEM (shipped) preset over user copies, then by name so the
//   winner never depends on how std::sort leaves equal elements. User copies of generic
//   presets inherit a generic filament_id from their parent, so preferring the user copy
//   can collapse a brand-specific match back to "Generic PLA" via the inherited id.
// Requires the preset's declared filament_type to equal the spool's base type
// (PLA/PETG/ABS/...) so we never auto-pick a PETG preset for a PLA spool.
// Falls back to a visible system base of the same type when nothing scores.
std::string CrealityPrintAgent::match_filament_preset(const PresetCollection& filaments,
                                                      const std::string& vendor,
                                                      const std::string& brand_name,
                                                      const std::string& base_type)
{
    if (base_type.empty())
        return {}; // a spool the printer could not name has no preset

    const std::string vendor_lower = to_lower(vendor);
    const std::string brand_lower  = to_lower(brand_name);
    const std::string type_lower   = to_lower(base_type);

    // Everything the spool told us about itself, as words. A word in a preset's name
    // that is not in here is a qualifier the spool never claimed.
    std::set<std::string> spool_words{"generic"};
    for (const std::string& src : {brand_lower, vendor_lower, type_lower})
        for (auto& w : name_words(src))
            spool_words.insert(std::move(w));

    struct Match
    {
        const Preset* preset;
        int score;
        bool is_user;
    };

    int considered = 0;
    std::vector<Match> exact_matches;
    for (const auto& p : filaments.get_presets()) {
        if (!p.is_visible || !p.is_compatible || filaments.get_preset_base(p) != &p)
            continue;
        ++considered;

        if (to_lower(p.config.get_filament_type()) != type_lower)
            continue;

        const std::string preset_vendor_lower = to_lower(p.config.get_filament_vendor());
        const std::string preset_name_lower   = to_lower(p.name);
        if (!vendor_lower.empty() && !brand_lower.empty() && preset_vendor_lower == vendor_lower && preset_name_lower == brand_lower)
            exact_matches.push_back({&p, 1000, !p.is_system && !p.is_default});
    }

    if (!exact_matches.empty()) {
        std::sort(exact_matches.begin(), exact_matches.end(), [](const Match& a, const Match& b) {
            if (a.is_user != b.is_user)
                return !a.is_user;
            return a.preset->setting_id < b.preset->setting_id;
        });
        BOOST_LOG_TRIVIAL(info) << "CrealityPrintAgent: exact matched spool {" << vendor << " " << brand_name << " (" << base_type
                                << ")} -> preset \"" << exact_matches.front().preset->name << "\"";
        return exact_matches.front().preset->setting_id;
    }

    // A fully identified CFS material absent from the local library must remain
    // unselected; fuzzy matching would silently substitute another material.
    if (!vendor_lower.empty() && !brand_lower.empty() && !type_lower.empty())
        return {};

    std::vector<Match> matches;
    for (const auto& p : filaments.get_presets()) {
        if (!p.is_visible || !p.is_compatible || filaments.get_preset_base(p) != &p)
            continue;

        if (to_lower(p.config.get_filament_type()) != type_lower)
            continue;

        const std::string name_lower = to_lower(p.name);
        int score                    = 0;
        if (!brand_lower.empty() && name_lower.find(brand_lower) != std::string::npos)
            score += 20;
        // Profile OR name - neither alone covers both the vendor's own generics and the
        // third party filaments shipped inside its bundle. See the header comment.
        if (!vendor_lower.empty() &&
            ((p.vendor != nullptr && to_lower(p.vendor->name) == vendor_lower) || name_lower.find(vendor_lower) != std::string::npos))
            score += 10;

        if (score == 0)
            continue;

        for (const auto& w : name_words(p.name))
            if (spool_words.count(w) == 0)
                score -= 5;

        matches.push_back({&p, score, !p.is_system && !p.is_default});
    }

    if (matches.empty()) {
        // Only a visible base of exactly this type; never sync another material to the CFS.
        const size_t fallback_idx     = filaments.first_visible_idx_by_type(base_type);
        const Preset* fallback_preset = fallback_idx == size_t(-1) ? nullptr : &filaments.preset(fallback_idx);
        const std::string fallback    = fallback_preset ? fallback_preset->filament_id : std::string();
        const bool fallback_ok        = fallback_preset && fallback_preset->config.opt_string("filament_type", 0u) == base_type;
        BOOST_LOG_TRIVIAL(info) << "CrealityPrintAgent: no preset scored for spool {" << vendor << " " << brand_name << " (" << base_type
                                << ")} after considering " << considered << " presets; falling back to generic preset id \"" << fallback
                                << "\"" << (fallback_ok ? "" : " (no visible base of this type; returning empty)");
        return fallback_ok ? fallback : std::string();
    }

    std::sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) {
        if (a.score != b.score)
            return a.score > b.score;
        if (a.is_user != b.is_user)
            return !a.is_user;                  // prefer system over user
        return a.preset->name < b.preset->name; // keep the winner deterministic
    });

    BOOST_LOG_TRIVIAL(info) << "CrealityPrintAgent: matched spool {" << vendor << " " << brand_name << " (" << base_type
                            << ")} -> preset \"" << matches.front().preset->name << "\" (score=" << matches.front().score << ", "
                            << matches.size() << " candidate(s) of " << considered << " considered)";
    return matches.front().preset->setting_id;
}

bool CrealityPrintAgent::fetch_device_info(const std::string& base_url,
                                           const std::string& api_key,
                                           MoonrakerDeviceInfo& info,
                                           std::string& error,
                                           const std::function<bool()>& /*cancelled*/) const
{
    std::string url = base_url;
    if (!url.empty() && url.back() == '/')
        url.pop_back();
    url += "/info";

    std::string body;
    unsigned status = 0;
    auto http       = Http::get(url);
    http.header("Authorization", "Bearer " + api_key)
        .timeout_connect(5)
        .timeout_max(10)
        .on_complete([&](std::string response, unsigned code) {
            body   = std::move(response);
            status = code;
        })
        .on_error([&](std::string response, std::string message, unsigned code) {
            body   = std::move(response);
            status = code;
            error  = std::move(message);
        })
        .perform_sync();

    if (status != 200) {
        if (error.empty())
            error = "HTTP error: " + std::to_string(status);
        return false;
    }

    const auto response = nlohmann::json::parse(body, nullptr, false);
    if (response.is_discarded()) {
        error = "Invalid JSON response from /info";
        return false;
    }

    const std::string model_id = response.value("model", std::string());
    if (model_id == "F012")
        info.dev_name = "Creality K2 Pro";
    else if (model_id == "F008")
        info.dev_name = "Creality K2 Plus";
    else if (model_id == "F021")
        info.dev_name = "Creality K2";
    else if (model_id == "F022")
        info.dev_name = "SPARKX i7";
    else
        info.dev_name = info.model_name.empty() ? info.dev_name : info.model_name;
    info.version  = response.value("version", std::string());
    info.model_id = model_id;
    BOOST_LOG_TRIVIAL(info) << "CrealityPrintAgent: /info succeeded, model=" << model_id << ", version=" << info.version;
    return true;
}

bool CrealityPrintAgent::parse_materials_response(const std::string& response, std::vector<K2Material>& materials, std::string& error)
{
    materials.clear();
    error.clear();
    try {
        const auto response_json = nlohmann::json::parse(response);
        if (!response_json.is_object() || !response_json.contains("retMaterials") || !response_json["retMaterials"].is_array()) {
            error = "invalid schema (missing retMaterials array)";
            return false;
        }

        std::vector<K2Material> parsed;
        parsed.reserve(response_json["retMaterials"].size());
        for (const auto& item : response_json["retMaterials"]) {
            if (!item.is_object() || !item.contains("base") || !item["base"].is_object()) {
                error = "invalid schema (retMaterials item missing base object)";
                return false;
            }

            const auto& base   = item["base"];
            const auto id_it   = base.find("id");
            const auto name_it = base.find("name");
            const auto type_it = base.find("meterialType");
            if (id_it == base.end() || !id_it->is_string() || id_it->get<std::string>().empty() || name_it == base.end() ||
                !name_it->is_string() || name_it->get<std::string>().empty() || type_it == base.end() || !type_it->is_string() ||
                type_it->get<std::string>().empty()) {
                error = "invalid schema (material base has invalid id, name, or meterialType)";
                return false;
            }

            K2Material material;
            material.id   = id_it->get<std::string>();
            material.name = name_it->get<std::string>();
            material.type = type_it->get<std::string>();
            if (const auto brand_it = base.find("brand"); brand_it != base.end()) {
                if (!brand_it->is_string()) {
                    error = "invalid schema (material base.brand is not a string)";
                    return false;
                }
                material.vendor = brand_it->get<std::string>();
            }
            if (const auto min_temp_it = base.find("minTemp"); min_temp_it != base.end()) {
                if (!min_temp_it->is_number()) {
                    error = "invalid schema (material base.minTemp is not a number)";
                    return false;
                }
                material.min_temp = min_temp_it->get<int>();
            }
            if (const auto max_temp_it = base.find("maxTemp"); max_temp_it != base.end()) {
                if (!max_temp_it->is_number()) {
                    error = "invalid schema (material base.maxTemp is not a number)";
                    return false;
                }
                material.max_temp = max_temp_it->get<int>();
            }
            parsed.push_back(std::move(material));
        }

        materials = std::move(parsed);
        return true;
    } catch (const std::exception& e) {
        error = std::string("JSON parse error: ") + e.what();
        return false;
    }
}

bool CrealityPrintAgent::material_cache_binding_matches(const K2MaterialCacheBinding& lhs, const K2MaterialCacheBinding& rhs)
{
    return material_cache_bindings_match(lhs, rhs);
}

void CrealityPrintAgent::activate_material_cache_connection(const K2MaterialCacheBinding& binding)
{
    if (binding.endpoint.empty() || binding.dev_id.empty())
        return;

    std::lock_guard<std::mutex> lock(material_cache_mutex);
    const auto cached = material_cache.find(binding.endpoint);
    if (cached != material_cache.end() && !material_cache_bindings_match(cached->second.binding, binding))
        material_cache.erase(cached);
    active_material_cache_connections[binding.endpoint] = binding;
}

void CrealityPrintAgent::deactivate_material_cache_connection(const K2MaterialCacheBinding& binding)
{
    if (binding.endpoint.empty() || binding.dev_id.empty())
        return;

    std::lock_guard<std::mutex> lock(material_cache_mutex);
    const auto active = active_material_cache_connections.find(binding.endpoint);
    if (active == active_material_cache_connections.end() || !material_cache_bindings_match(active->second, binding))
        return;

    active_material_cache_connections.erase(active);
    const auto cached = material_cache.find(binding.endpoint);
    if (cached != material_cache.end() && material_cache_bindings_match(cached->second.binding, binding))
        material_cache.erase(cached);
}

void CrealityPrintAgent::store_materials_for_connection(const K2MaterialCacheBinding& binding, std::vector<K2Material> materials)
{
    std::lock_guard<std::mutex> lock(material_cache_mutex);
    const auto active = active_material_cache_connections.find(binding.endpoint);
    if (active == active_material_cache_connections.end() || !material_cache_bindings_match(active->second, binding))
        return;

    material_cache[binding.endpoint] = {binding, std::move(materials)};
}

std::vector<K2Material> CrealityPrintAgent::get_cached_materials_for_connection(const K2MaterialCacheBinding& binding)
{
    std::lock_guard<std::mutex> lock(material_cache_mutex);
    const auto active = active_material_cache_connections.find(binding.endpoint);
    const auto cached = material_cache.find(binding.endpoint);
    if (active == active_material_cache_connections.end() || cached == material_cache.end() ||
        !material_cache_bindings_match(active->second, binding) || !material_cache_bindings_match(cached->second.binding, binding))
        return {};

    return cached->second.materials;
}

std::vector<K2Material> CrealityPrintAgent::get_materials_for_connection(const ConnectionSnapshot& connection,
                                                                         unsigned long long connection_epoch,
                                                                         bool& material_library_is_live)
{
    material_library_is_live = false;
    const K2MaterialCacheBinding binding{connection.info.dev_ip, connection.info.dev_id, connection.generation, connection_epoch};
    DynamicPrintConfig config;
    config.set_key_value("print_host", new ConfigOptionString("http://" + binding.endpoint));
    config.set_key_value("print_host_webui", new ConfigOptionString(""));
    config.set_key_value("printhost_cafile", new ConfigOptionString(""));
    config.set_key_value("printhost_port", new ConfigOptionString(""));
    config.set_key_value("printhost_apikey", new ConfigOptionString(connection.info.api_key));
    config.set_key_value("printhost_ssl_ignore_revoke", new ConfigOptionBool(false));

    CrealityPrint host(&config);
    std::vector<K2Material> materials;
    std::string error;
    if (parse_materials_response(host.query_materials(), materials, error)) {
        if (is_current_connection(connection, connection_epoch)) {
            material_library_is_live = true;
            store_materials_for_connection(binding, materials);
        }
        BOOST_LOG_TRIVIAL(info) << "CrealityPrintAgent: loaded " << materials.size() << " printer material(s)";
        return materials;
    }

    BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent: material library query failed (" << error << ")";
    if (!is_current_connection(connection, connection_epoch))
        return {};

    const std::vector<K2Material> cached = get_cached_materials_for_connection(binding);
    if (cached.empty())
        return {};
    BOOST_LOG_TRIVIAL(info) << "CrealityPrintAgent: using " << cached.size() << " cached printer material(s)";
    return cached;
}

std::vector<K2Material> CrealityPrintAgent::get_cached_materials_for_ip(const std::string& ip)
{
    std::lock_guard<std::mutex> lock(material_cache_mutex);
    const auto active = active_material_cache_connections.find(ip);
    const auto cached = material_cache.find(ip);
    if (active == active_material_cache_connections.end() || cached == material_cache.end() ||
        !material_cache_bindings_match(active->second, cached->second.binding))
        return {};

    return cached->second.materials;
}

std::string CrealityPrintAgent::k2_material_setting_id(const K2Material& material)
{
    if (material.id.empty())
        return {};

    std::string setting_id = "k2material:v1:";
    setting_id.reserve(setting_id.size() + 3 +
                       2 * (material.id.size() + material.vendor.size() + material.name.size() + material.type.size()));
    append_hex_k2_material_identity_field(setting_id, material.id);
    setting_id += ':';
    append_hex_k2_material_identity_field(setting_id, material.vendor);
    setting_id += ':';
    append_hex_k2_material_identity_field(setting_id, material.name);
    setting_id += ':';
    append_hex_k2_material_identity_field(setting_id, material.type);
    return setting_id;
}

std::string CrealityPrintAgent::match_k2_material(const std::vector<K2Material>& materials,
                                                  const std::string& vendor,
                                                  const std::string& name,
                                                  const std::string& type)
{
    if (name.empty() || type.empty())
        return {};

    auto lower = [](std::string value) {
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return std::tolower(c); });
        return value;
    };
    const auto vendor_key = lower(vendor);
    const auto name_key   = lower(name);
    const auto type_key   = lower(type);
    std::string match_id;
    for (const auto& material : materials) {
        if (material.id.empty() || material.name.empty() || material.type.empty() || lower(material.vendor) != vendor_key ||
            lower(material.name) != name_key || lower(material.type) != type_key)
            continue;

        const std::string candidate_id = k2_material_setting_id(material);
        if (candidate_id.empty())
            continue;
        // boxsInfo cannot distinguish duplicate metadata. A live identity is
        // safe only when all matching material definitions encode identically.
        if (!match_id.empty() && match_id != candidate_id)
            return {};
        match_id = candidate_id;
    }
    return match_id;
}

std::string CrealityPrintAgent::cfs_slot_cache_id_from_ams_request(const std::string& setting_id, const std::string& legacy_tray_info_idx)
{
    // K2 material selections are recovered from the live material library;
    // only an actual local setting ID belongs in the local slot cache. Do not
    // fall back when a K2 ID was supplied: tray_info_idx may be a shared
    // filament_id and is not a unique local preset identity.
    if (!setting_id.empty())
        return is_k2_material_id(setting_id) ? std::string() : setting_id;
    return legacy_tray_info_idx;
}

std::string CrealityPrintAgent::resolve_cfs_tray_info_idx(const CFSSlotMaterialCacheEntry* cached_material,
                                                          const std::vector<K2Material>& materials,
                                                          const CFSSlot& slot)
{
    // A local setting_id represents the user's explicit preset selection. The
    // K2 material library cannot distinguish local tuning, so it must not
    // replace a metadata-matching local cache entry.
    if (cached_material != nullptr && cfs_slot_metadata_matches(*cached_material, slot) && !cached_material->material_id.empty() &&
        !is_k2_material_id(cached_material->material_id))
        return cached_material->material_id;

    // Firmware material IDs are a fallback for slots without a local preset.
    if (const std::string material_id = match_k2_material(materials, slot.vendor, slot.brand_name, slot.filament_type); !material_id.empty())
        return material_id;

    // Restore a matching cached K2 identity when the library is unavailable.
    if (cached_material != nullptr && cfs_slot_metadata_matches(*cached_material, slot) && !cached_material->material_id.empty())
        return cached_material->material_id;

    const std::string type = normalize_filament_type(slot.filament_type);
    // An identity with a material name and type that did not match uniquely
    // cannot be mapped safely. An empty vendor is a legal, exact K2 tuple
    // field rather than an incomplete identity.
    if (!slot.brand_name.empty() && !type.empty())
        return {};

    return map_filament_type_to_generic_id(type);
}

bool CrealityPrintAgent::is_k2_plus_model_id(const std::string& model_id)
{
    std::string normalized;
    normalized.reserve(model_id.size());
    for (const unsigned char c : model_id) {
        if (std::isalnum(c))
            normalized += static_cast<char>(std::tolower(c));
    }
    return normalized == "f008" || normalized == "crealityk2plus" || normalized == "k2plus";
}

bool CrealityPrintAgent::supports_chamber_temperature_control_model_id(const std::string& model_id)
{
    std::string normalized;
    normalized.reserve(model_id.size());
    for (const unsigned char c : model_id) {
        if (std::isalnum(c))
            normalized += static_cast<char>(std::tolower(c));
    }
    return normalized == "f008" || normalized == "f012" || normalized == "crealityk2plus" || normalized == "k2plus" ||
           normalized == "crealityk2pro" || normalized == "k2pro";
}

bool CrealityPrintAgent::is_telemetry_read_timeout(const boost::system::error_code& error)
{
    // expires_after() cancels the pending read when its deadline passes. Depending on how
    // the cancel surfaces, that is reported as beast's timeout or as a plain operation
    // abort; both mean "no frame arrived in time", not a broken connection.
    return error == beast::error::timeout || error == boost::asio::error::operation_aborted;
}

bool CrealityPrintAgent::telemetry_silence_timeout_exhausted(unsigned int elapsed_silence_ticks)
{
    return elapsed_silence_ticks >= telemetry_silence_timeout_limit;
}

bool CrealityPrintAgent::is_current_connection(const ConnectionSnapshot& connection, unsigned long long connection_epoch) const
{
    if (!m_connection_active.load(std::memory_order_acquire) || m_connection_epoch.load(std::memory_order_acquire) != connection_epoch)
        return false;

    const ConnectionSnapshot current = get_connection_snapshot();
    return current.state == connection.state && current.generation == connection.generation &&
           current.info.dev_id == connection.info.dev_id && current.info.dev_ip == connection.info.dev_ip &&
           current.info.base_url == connection.info.base_url;
}

struct CrealityPrintAgent::FirmwareBoxIdsState
{
    mutable std::mutex mutex;
    std::map<int, int> ids; // UI AMS index -> raw K2 box.id
    // K2 boxsInfo omits material base.id, so retain the selected identity only
    // alongside the CFS metadata it was selected for on this connection.
    std::map<std::pair<int, int>, CFSSlotMaterialCacheEntry> slot_material_ids;
    unsigned long long connection_generation = 0;
    unsigned long long connection_epoch      = 0;
    std::string dev_id;
    std::string endpoint;
    std::atomic<unsigned long long> active_connection_epoch{0};
    std::atomic<bool> connection_active{false};
};

void CrealityPrintAgent::update_firmware_box_ids(const std::shared_ptr<FirmwareBoxIdsState>& state,
                                                 const std::vector<CFSBox>& boxes,
                                                 const std::vector<CFSSlot>& slots,
                                                 const ConnectionSnapshot& connection,
                                                 unsigned long long connection_epoch)
{
    if (!state || !state->connection_active.load(std::memory_order_acquire) ||
        state->active_connection_epoch.load(std::memory_order_acquire) != connection_epoch)
        return;

    std::map<int, int> firmware_box_ids;
    std::map<int, bool> active_firmware_box_ids;
    for (const CFSBox& box : boxes) {
        if (box.box_id >= 0 && box.firmware_box_id >= 0) {
            firmware_box_ids.emplace(box.box_id, box.firmware_box_id);
            active_firmware_box_ids.emplace(box.firmware_box_id, true);
        }
    }
    std::map<std::pair<int, int>, const CFSSlot*> reported_slots;
    for (const CFSSlot& slot : slots) {
        const auto box = firmware_box_ids.find(slot.box_id);
        if (box != firmware_box_ids.end() && slot.slot_id >= 0)
            reported_slots[{box->second, slot.slot_id}] = &slot;
    }

    std::lock_guard<std::mutex> lock(state->mutex);
    // Revalidate while holding the map lock. connect/disconnect deactivates this
    // state before clearing it, so an expired payload cannot repopulate the map.
    if (!state->connection_active.load(std::memory_order_acquire) ||
        state->active_connection_epoch.load(std::memory_order_acquire) != connection_epoch)
        return;

    state->ids = std::move(firmware_box_ids);
    for (auto it = state->slot_material_ids.begin(); it != state->slot_material_ids.end();) {
        const auto slot = reported_slots.find(it->first);
        if (active_firmware_box_ids.find(it->first.first) == active_firmware_box_ids.end() || slot == reported_slots.end() ||
            !cfs_slot_metadata_matches(it->second, *slot->second))
            it = state->slot_material_ids.erase(it);
        else
            ++it;
    }
    state->connection_generation = connection.generation;
    state->connection_epoch      = connection_epoch;
    state->dev_id                = connection.info.dev_id;
    state->endpoint              = connection.info.dev_ip;
}

void CrealityPrintAgent::clear_firmware_box_ids()
{
    const auto state = m_firmware_box_ids_state;
    if (!state)
        return;

    std::lock_guard<std::mutex> lock(state->mutex);
    state->ids.clear();
    state->slot_material_ids.clear();
    state->connection_generation = 0;
    state->connection_epoch      = 0;
    state->dev_id.clear();
    state->endpoint.clear();
}

std::optional<int> CrealityPrintAgent::firmware_box_id_for_ams_index(int ams_index,
                                                                     const ConnectionSnapshot& connection,
                                                                     unsigned long long connection_epoch) const
{
    if (ams_index < 0 || !is_current_connection(connection, connection_epoch))
        return std::nullopt;

    const auto state = m_firmware_box_ids_state;
    if (!state || !state->connection_active.load(std::memory_order_acquire) ||
        state->active_connection_epoch.load(std::memory_order_acquire) != connection_epoch)
        return std::nullopt;

    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->connection_active.load(std::memory_order_acquire) ||
        state->active_connection_epoch.load(std::memory_order_acquire) != connection_epoch ||
        state->connection_generation != connection.generation || state->connection_epoch != connection_epoch ||
        state->dev_id != connection.info.dev_id || state->endpoint != connection.info.dev_ip)
        return std::nullopt;

    const auto firmware_box_id = state->ids.find(ams_index);
    return firmware_box_id == state->ids.end() ? std::nullopt : std::optional<int>(firmware_box_id->second);
}
void CrealityPrintAgent::update_cfs_slot_material_id(int firmware_box_id,
                                                     int slot_id,
                                                     const std::string& material_id,
                                                     const std::string& vendor,
                                                     const std::string& name,
                                                     const std::string& type,
                                                     const ConnectionSnapshot& connection,
                                                     unsigned long long connection_epoch)
{
    if (firmware_box_id < 0 || slot_id < 0 || !is_current_connection(connection, connection_epoch))
        return;

    const auto state = m_firmware_box_ids_state;
    if (!state || !state->connection_active.load(std::memory_order_acquire) ||
        state->active_connection_epoch.load(std::memory_order_acquire) != connection_epoch)
        return;

    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->connection_active.load(std::memory_order_acquire) ||
        state->active_connection_epoch.load(std::memory_order_acquire) != connection_epoch ||
        state->connection_generation != connection.generation || state->connection_epoch != connection_epoch ||
        state->dev_id != connection.info.dev_id || state->endpoint != connection.info.dev_ip)
        return;

    const std::pair<int, int> slot_key{firmware_box_id, slot_id};
    // A successful modifyMaterial may select either a persisted K2 material or
    // an Orca-local preset. Keep either identity with the exact firmware
    // metadata so the refresh triggered below can restore its setting_id.
    if (!material_id.empty())
        state->slot_material_ids[slot_key] = {vendor, name, type, material_id};
    else
        state->slot_material_ids.erase(slot_key);
}

std::string CrealityPrintAgent::resolve_cfs_slot_tray_info_idx(int firmware_box_id,
                                                               int slot_id,
                                                               const std::vector<K2Material>& materials,
                                                               const CFSSlot& slot,
                                                               const ConnectionSnapshot& connection,
                                                               unsigned long long connection_epoch,
                                                               bool material_library_is_live)
{
    if (firmware_box_id < 0 || slot_id < 0 || !is_current_connection(connection, connection_epoch))
        return resolve_cfs_tray_info_idx(nullptr, materials, slot);

    const auto state = m_firmware_box_ids_state;
    if (!state || !state->connection_active.load(std::memory_order_acquire) ||
        state->active_connection_epoch.load(std::memory_order_acquire) != connection_epoch)
        return resolve_cfs_tray_info_idx(nullptr, materials, slot);

    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->connection_active.load(std::memory_order_acquire) ||
        state->active_connection_epoch.load(std::memory_order_acquire) != connection_epoch ||
        state->connection_generation != connection.generation || state->connection_epoch != connection_epoch ||
        state->dev_id != connection.info.dev_id || state->endpoint != connection.info.dev_ip)
        return resolve_cfs_tray_info_idx(nullptr, materials, slot);

    const std::pair<int, int> slot_key{firmware_box_id, slot_id};
    auto cached = state->slot_material_ids.find(slot_key);
    if (cached != state->slot_material_ids.end() && !cfs_slot_metadata_matches(cached->second, slot))
        cached = state->slot_material_ids.erase(cached);

    const CFSSlotMaterialCacheEntry* cached_material = cached == state->slot_material_ids.end() ? nullptr : &cached->second;
    // A failed reqMaterials query may return an older, connection-bound K2
    // library. Never let that fallback displace a successful local
    // modifyMaterial selection; only a live library may supersede it.
    if (!material_library_is_live && cached_material != nullptr && !is_persisted_k2_material_id(cached_material->material_id))
        return cached_material->material_id;
    const std::string material_id = resolve_cfs_tray_info_idx(cached_material, materials, slot);
    // A live exact K2 library match supersedes a prior local preset cache. Do
    // not cache generic type fallbacks: they carry no slot-specific identity.
    if (is_persisted_k2_material_id(material_id) && (cached == state->slot_material_ids.end() || cached->second.material_id != material_id))
        state->slot_material_ids[slot_key] = {slot.vendor, slot.brand_name, slot.filament_type, material_id};
    return material_id;
}

CrealityPrintAgent::CrealityPrintAgent(std::string log_dir)
    : MoonrakerPrinterAgent(std::move(log_dir)), m_firmware_box_ids_state(std::make_shared<FirmwareBoxIdsState>())
{}

AgentInfo CrealityPrintAgent::get_agent_info_static()
{
    return AgentInfo{CREALITYPRINT_PRINTER_AGENT_ID, "CrealityPrint", CrealityPrintAgent_VERSION,
                     "Creality K-series printer agent (CFS-aware filament sync)"};
}

std::string CrealityPrintAgent::normalize_filament_type(const std::string& filament_type)
{
    static const std::vector<std::string> bases = {"PETG", "PET", "PLA", "ABS", "ASA", "TPU", "PC", "PA", "PVA", "HIPS"};
    for (const auto& base : bases) {
        if (filament_type.rfind(base, 0) == 0)
            return base;
    }
    return filament_type;
}

// Parse the boxsInfo JSON returned by CrealityPrint::query_boxes_info().
// Schema (verified 2026-08-07 against K2 Pro firmware v1.1.260206):
//   { "boxsInfo": { "materialBoxs": [
//     { "id": int, "state": int, "type": int,    // type 0 = CFS, 1 = single-spool external
//       "temp": float, "humidity": float,        // box-level environment (K2 Pro+)
//       "materials": [
//         { "id": int, "state": int,             // state 1 = loaded
//           "vendor": str, "type": str, "name": str, // all "" for an unknown RFID tag
//           "color": "#dRRGGBB" }, ...
//       ]}, ...
//   ]}}
bool CrealityPrintAgent::parse_cfs_response(const std::string& response,
                                            std::vector<CFSSlot>& slots,
                                            std::vector<CFSBox>& boxes,
                                            std::string& error)
{
    slots.clear();
    boxes.clear();
    error.clear();
    if (response.empty()) {
        error = "empty response";
        return false;
    }

    try {
        const json response_json = json::parse(response);
        if (!response_json.is_object() || !response_json.contains("boxsInfo") || !response_json["boxsInfo"].is_object() ||
            !response_json["boxsInfo"].contains("materialBoxs") || !response_json["boxsInfo"]["materialBoxs"].is_array()) {
            error = "invalid schema (missing boxsInfo.materialBoxs array)";
        return false;
    }

        std::vector<CFSSlot> parsed_slots;
        std::vector<CFSBox> parsed_boxes;
        int cfs_index = 0;
        for (const auto& box : response_json["boxsInfo"]["materialBoxs"]) {
            if (!box.is_object()) {
                error = "invalid schema (materialBoxs item is not an object)";
        return false;
    }

            const auto id_it        = box.find("id");
            const auto state_it     = box.find("state");
            const auto type_it      = box.find("type");
            const auto materials_it = box.find("materials");
            if (id_it == box.end() || !id_it->is_number_integer() || state_it == box.end() || !state_it->is_number_integer() ||
                type_it == box.end() || !type_it->is_number_integer() || materials_it == box.end() || !materials_it->is_array()) {
                error = "invalid schema (CFS box has invalid id, state, type, or materials)";
                return false;
            }

            const int firmware_box_id = id_it->get<int>();
            const int box_state       = state_it->get<int>();
            const int box_type        = type_it->get<int>();
            if (box_state != 1 || box_type != 0)
                continue; // inactive boxes and the external spool holder are not CFS AMS units

        int box_humidity = -1;
            float box_temperature = -1.0f;
            if (const auto humidity_it = box.find("humidity"); humidity_it != box.end()) {
                if (!humidity_it->is_number()) {
                    error = "invalid schema (CFS box humidity is not a number)";
                    return false;
                }
                box_humidity = static_cast<int>(std::lround(humidity_it->get<float>()));
            }
            if (const auto temperature_it = box.find("temp"); temperature_it != box.end()) {
                if (!temperature_it->is_number()) {
                    error = "invalid schema (CFS box temp is not a number)";
                    return false;
                }
                box_temperature = temperature_it->get<float>();
            }

            for (const auto& material : *materials_it) {
                if (!material.is_object()) {
                    error = "invalid schema (CFS material is not an object)";
                    return false;
                }
                // Only the slot identity is structural. Text fields are read leniently
                // below: a firmware that reports null or a number there means "unknown",
                // and must not discard the whole box.
                const auto material_id_it    = material.find("id");
                const auto material_state_it = material.find("state");
                if (material_id_it == material.end() || !material_id_it->is_number_integer() || material_state_it == material.end() ||
                    !material_state_it->is_number_integer()) {
                    error = "invalid schema (CFS material has invalid id or state)";
                    return false;
                }
            }

            const int ui_box_id = cfs_index++;
            parsed_boxes.push_back({ui_box_id, firmware_box_id, box_humidity, box_temperature});
            for (const auto& material : *materials_it) {
                // A null or mistyped text field means the firmware could not name it.
                const auto text_field = [](const json& mat, const char* key) {
                    const auto it = mat.find(key);
                    return (it != mat.end() && it->is_string()) ? it->get<std::string>() : std::string{};
                };
                const int material_state         = material["state"].get<int>();
                const std::string vendor         = text_field(material, "vendor");
                const std::string material_type  = text_field(material, "type");
                const std::string material_color = text_field(material, "color");
                if (material_state == 0 || (vendor.empty() && material_type.empty() && material_color.empty()))
                    continue; // explicitly empty or a blank entry; a coloured spool stays visible

                CFSSlot slot;
                slot.box_id        = ui_box_id;
                slot.slot_id       = material["id"].get<int>();
                slot.vendor        = vendor;
                slot.brand_name    = text_field(material, "name");
                slot.filament_type = material_type;
                slot.color_hex     = material_color.empty() ? std::string("#FFFFFF") : material_color;
                // Creality reports colour as "#0RRGGBB". Normalize to the
                // standard six-digit colour used by the AMS payload.
                if (slot.color_hex.size() == 8 && slot.color_hex[0] == '#')
                    slot.color_hex = "#" + slot.color_hex.substr(2);
                parsed_slots.push_back(std::move(slot));
        }
    }

        slots = std::move(parsed_slots);
        boxes = std::move(parsed_boxes);
    return true;
    } catch (const std::exception& e) {
        slots.clear();
        boxes.clear();
        error = std::string("JSON parse error: ") + e.what();
        return false;
    }
}

bool CrealityPrintAgent::fetch_filament_info(std::string dev_id, FilamentSyncMode /*sync_mode*/)
{
    const ConnectionSnapshot connection       = get_connection_snapshot();
    const unsigned long long connection_epoch = m_connection_epoch.load(std::memory_order_acquire);
    if (connection.info.dev_id != dev_id || connection.info.dev_ip.empty() || !is_current_connection(connection, connection_epoch)) {
        BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent::fetch_filament_info: stale or incomplete connection snapshot";
        return false;
    }

    DynamicPrintConfig cfg;
    cfg.set_key_value("print_host", new ConfigOptionString("http://" + connection.info.dev_ip));
    cfg.set_key_value("print_host_webui", new ConfigOptionString(""));
    cfg.set_key_value("printhost_cafile", new ConfigOptionString(""));
    cfg.set_key_value("printhost_port", new ConfigOptionString(""));
    cfg.set_key_value("printhost_apikey", new ConfigOptionString(connection.info.api_key));
    cfg.set_key_value("printhost_ssl_ignore_revoke", new ConfigOptionBool(false));

    CrealityPrint host(&cfg);
    if (!host.supports_multi_color_print()) {
        if (!is_current_connection(connection, connection_epoch))
            return false;
        BOOST_LOG_TRIVIAL(info) << "CrealityPrintAgent: " << host.model_name() << " is not CFS-capable, deferring to base Moonraker agent";
        return MoonrakerPrinterAgent::fetch_filament_info(std::move(dev_id));
    }
    start_telemetry(connection, connection_epoch);

    // Do not create a reader for a request whose connection was replaced while
    // the printer capability probe was in flight.
    if (!is_current_connection(connection, connection_epoch))
        return false;
    // Refresh the material library before resolving CFS slots. Exact local
    // preset metadata and the slot cache take precedence over K2 identities.
    bool material_library_is_live           = false;
    const std::vector<K2Material> materials = get_materials_for_connection(connection, connection_epoch, material_library_is_live);
    const std::string response              = host.query_boxes_info();

    std::vector<CFSSlot> slots;
    std::vector<CFSBox> boxes;
    std::string parse_err;
    if (!parse_cfs_response(response, slots, boxes, parse_err)) {
        // Keep the prior firmware-ID mapping on a failed read; it remains valid
        // for a retry and prevents malformed telemetry from clearing the UI.
        BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent: CFS query failed (" << parse_err << ")";
        return false;
    }

    // Every result is committed only if both the base connection generation and
    // this agent's switch epoch still identify the same device endpoint.
    if (!is_current_connection(connection, connection_epoch)) {
        BOOST_LOG_TRIVIAL(debug) << "CrealityPrintAgent: discarding CFS result from stale connection";
        return false;
    }

    BOOST_LOG_TRIVIAL(info) << "CrealityPrintAgent: " << boxes.size() << " CFS box(es), " << slots.size() << " loaded slot(s)";
    std::map<std::pair<int, int>, const CFSSlot*> by_position;
    for (const auto& slot : slots)
        by_position[{slot.box_id, slot.slot_id}] = &slot;

    const int max_slots = static_cast<int>(boxes.size()) * 4;
    std::vector<AmsTrayData> trays;
    trays.reserve(max_slots);
    for (const CFSBox& box : boxes) {
        for (int slot_id = 0; slot_id < 4; ++slot_id) {
            AmsTrayData tray;
            tray.slot_index       = box.box_id * 4 + slot_id;
            tray.humidity_percent = box.humidity_percent;
            tray.box_temperature  = box.box_temperature;

            const auto position = by_position.find({box.box_id, slot_id});
            if (position != by_position.end()) {
                const CFSSlot& slot = *position->second;
                tray.has_filament   = true;
                tray.tray_type      = normalize_filament_type(slot.filament_type);
                tray.tray_vendor    = slot.vendor;
                tray.tray_name      = slot.brand_name;
                tray.tray_color     = slot.color_hex;
                // A successful modifyMaterial stores the selected local preset in
                // the connection-bound slot cache. Restore that identity first;
                // vendor/name/type alone cannot distinguish Generic ASA from its
                // Creality ASA sibling because multiple presets share the alias.
                std::string resolved_tray_info_idx = resolve_cfs_slot_tray_info_idx(box.firmware_box_id, slot.slot_id, materials, slot,
                                                                                    connection, connection_epoch, material_library_is_live);
                // For a newly observed slot, recover a unique local preset from
                // complete firmware metadata before falling back to the K2 library.
                if (resolved_tray_info_idx.empty() && GUI::wxGetApp().preset_bundle)
                    resolved_tray_info_idx = match_exact_local_filament_preset(GUI::wxGetApp().preset_bundle->filaments, slot.vendor,
                                                                               slot.brand_name, tray.tray_type);
                tray.tray_info_idx = std::move(resolved_tray_info_idx);
            }
                trays.push_back(std::move(tray));
        }
    }

    if (!is_current_connection(connection, connection_epoch))
        return false;

    const int ams_count = static_cast<int>(boxes.size());
    // DeviceManager keys every printer resource (display name, fans, chamber, series) by
    // the resources/printers file stem. The saved local-machine printer_type is the
    // Creality profile model id ("Creality_K2_Pro"), which names no resource file, so
    // publish the firmware model code ("F012") that does. Without this the CFS edit
    // dialog resolves an empty display name and its filament list comes up empty.
    // Only publish a printer type that names a resources/printers file; before /info
    // answers, info.model_id still holds the saved profile model id.
    const std::string resource_printer_type =
        DevPrinterConfigUtil::get_printer_display_name(connection.info.model_id).empty() ? std::string() : connection.info.model_id;
    build_ams_payload(ams_count, max_slots - 1, trays, DevAmsType::AMS, connection, resource_printer_type,
                      [state = m_firmware_box_ids_state, boxes = std::move(boxes), slots = std::move(slots), connection, connection_epoch] {
                          CrealityPrintAgent::update_firmware_box_ids(state, boxes, slots, connection, connection_epoch);
                      });
    return true;
}

int CrealityPrintAgent::send_message_to_printer(std::string dev_id, std::string json_str, int qos, int flag)
{
    bool recognized_k2_command = false;
    try {
        const nlohmann::json request = nlohmann::json::parse(json_str);
        nlohmann::json params;
        const ConnectionSnapshot connection       = get_connection_snapshot();
        const unsigned long long connection_epoch = m_connection_epoch.load(std::memory_order_acquire);
        bool intercepted                          = false;
        bool refresh_filament                     = false;
        std::optional<int> requested_box_temp_target;
        std::optional<std::pair<int, int>> modified_cfs_slot;
        std::string modified_cfs_material_id;
        std::string modified_cfs_vendor;
        std::string modified_cfs_name;
        std::string modified_cfs_type;

        // Bambu Device Tab commands -> K2 CuraPrint WebSocket fields.
        // Field names are from community RE; verify on a real K2.
        if (request.contains("system") && request["system"].contains("command") && request["system"]["command"] == "ledctrl" &&
            request["system"].contains("led_node")) {
            const auto& system     = request["system"];
            const std::string node = system["led_node"].get<std::string>();
            if (node == "chamber_light2")
                return BAMBU_NETWORK_SUCCESS;
            if (node == "chamber_light") {
                recognized_k2_command = true;
                // Bambu ledctrl -> K2 lightSw. K2 exposes one chamber light.
                const std::string mode = system["led_mode"].get<std::string>();
                params["lightSw"]      = mode == "on" || mode == "flashing" ? 1 : 0;
                intercepted            = true;
            }
        } else if (request.contains("print") && request["print"].contains("command")) {
            const auto& print         = request["print"];
            const std::string command = print["command"].get<std::string>();
            recognized_k2_command = command == "set_fan" || command == "set_airduct" || command == "set_ctt" || command == "set_bed_temp" ||
                                    command == "set_nozzle_temp" || command == "gcode_line" || command == "set_extrusion_length" ||
                                    command == "ams_change_filament" || command == "ams_filament_setting";

            if (command == "set_fan") {
                // Bambu set_fan -> K2 fan channels.
                const int fan_index = print["fan_index"].get<int>();
                const int speed     = print["speed"].get<int>();
                if (fan_index == 0 || fan_index == 1)
                    params["fan"] = speed;
                else if (fan_index == 2)
                    params["fanCase"] = speed;
                else if (fan_index == 3)
                    params["fanAuxiliary"] = speed;
                else {
                    BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent: unsupported fan_index=" << fan_index;
                    return BAMBU_NETWORK_ERR_INVALID_RESULT;
                }
                intercepted = true;
            } else if (command == "set_airduct") {
                // Bambu set_airduct -> K2 case fan; semantics unverified on K2.
                const int mode_id = print["modeId"].get<int>();
                const int submode = print["submode"].get<int>();
                if (mode_id == 0)
                    params["fanCase"] = 0;
                else if (mode_id > 0 && submode > 0)
                    params["fanCase"] = 255;
                else {
                    BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent: unsupported airduct modeId=" << mode_id << ", submode=" << submode;
                    return BAMBU_NETWORK_ERR_INVALID_RESULT;
                }
                intercepted = true;
            } else if (command == "set_ctt") {
                if (!supports_chamber_temperature_control_model_id(connection.info.model_id)) {
                    BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent: chamber control unavailable for " << connection.info.model_id;
                    return BAMBU_NETWORK_ERR_INVALID_RESULT;
                }
                const int target          = print["ctt_val"].get<int>();
                params["boxTempControl"]  = target;
                requested_box_temp_target = target;
                intercepted               = true;
            } else if (command == "set_bed_temp") {
                // Bambu set_bed_temp -> K2 bed heater target.
                params["bedTempControl"] = {{"num", 0}, {"val", print["temp"].get<int>()}};
                intercepted              = true;
            } else if (command == "set_nozzle_temp") {
                // Bambu set_nozzle_temp -> K2 nozzle heater target.
                params["nozzleTempControl"] = print["target_temp"].get<int>();
                intercepted                 = true;
            } else if (command == "gcode_line") {
                // Orca sends M104/M140/M141 as gcode_line when m_support_mqtt_bet_ctrl
                // is false (the K2 case). Translate to K2 heater target fields.
                const std::string gcode = print["param"].get<std::string>();
                const std::regex re(R"((M(?:104|140|141|106))\s+(?:P(\d+)\s+)?S(\d+))");
                std::smatch m;
                if (std::regex_search(gcode, m, re)) {
                    const std::string code = m[1].str();
                    const int target       = std::stoi(m[3].str());
                    if (code == "M104")
                        params["nozzleTempControl"] = target;
                    else if (code == "M140")
                        params["bedTempControl"] = {{"num", 0}, {"val", target}};
                    else if (code == "M141") {
                        if (!supports_chamber_temperature_control_model_id(connection.info.model_id))
                            return BAMBU_NETWORK_ERR_INVALID_RESULT;
                        params["boxTempControl"]  = target;
                        requested_box_temp_target = target;
                    } else if (code == "M106") {
                        // UI fan control (K2 is_enable_np==false, so fan sliders
                        // arrive as M106 P{id} S{0-255}). AIR_FUN ids used by the
                        // UI: 1=Parts, 2=Aux, 3=Exhaust. K2 (F012) treats the fan/
                        // fanCase/fanAuxiliary fields as pure on/off switches and
                        // ignores per-channel pct writes; CrealityPrint controls
                        // speed via gcode (M106 P0/P1/P2 = model/case/side).
                        // K2 Plus (F008) is the exception: its model fan uses the
                        // modelFanPct field; all other CFS-capable models use their
                        // normal gcode path.
                        // Telemetry may not have delivered its first frame yet;
                        // route against the generation-protected connection identity.
                        const bool is_k2_plus = is_k2_plus_model_id(connection.info.model_id);
                        const int p           = m[2].matched ? std::stoi(m[2].str()) : 0;
                        const char* k2_fan;
                        if (p == 0 || p == 1)
                            k2_fan = "P0";
                        else if (p == 2)
                            k2_fan = "P1";
                        else if (p == 3)
                            k2_fan = "P2";
                        else {
                            BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent: unsupported M106 P" << p;
                            return BAMBU_NETWORK_ERR_INVALID_RESULT;
                        }
                        if (target == 0 || target == 255) {
                            // Full on/off -> firmware switch field (proven working).
                            if (p == 0 || p == 1)
                                params["fan"] = target;
                            else if (p == 2)
                                params["fanCase"] = target;
                            else
                                params["fanAuxiliary"] = target;
                        } else if (is_k2_plus && (p == 0 || p == 1)) {
                            // K2 Plus model fan: official path is the pct field.
                            params["modelFanPct"] = static_cast<int>(std::round(target / 2.55));
                        } else {
                            // Partial speed -> K2 Klipper gcode (web bundle path).
                            params["gcodeCmd"] = std::string("M106 ") + k2_fan + " S" + std::to_string(target);
                        }
                    }
                    intercepted = true;
                } else {
                    // K2 gcode passthrough: strip K1-only wrapper macros (M211/M1002)
                    // and keep the relative-mode move lines (G91/G1/G0/M83) plus home
                    // and calibration (G28/G29). K2 Klipper understands these natively.
                    std::istringstream iss(gcode);
                    std::string line;
                    std::string k2_gcode;
                    bool has_move = false;
                    while (std::getline(iss, line)) {
                        const size_t b = line.find_first_not_of(" \t\r\n");
                        if (b == std::string::npos)
                            continue;
                        const size_t e = line.find_last_not_of(" \t\r\n");
                        line           = line.substr(b, e - b + 1);
                        if (line.rfind("M211", 0) == 0 || line.rfind("M1002", 0) == 0)
                continue;
                        if (line.rfind("G", 0) == 0 || line.rfind("M83", 0) == 0) {
                            if (!k2_gcode.empty())
                                k2_gcode += "\n";
                            k2_gcode += line;
                            has_move = true;
                        }
                    }
                    if (has_move) {
                        // K2 firmware homes XY and Z as two separate commands; mirror
                        // that for a full home (bare "G28").
                        if (k2_gcode == "G28")
                            k2_gcode = "G28 X Y\nG28 Z";
                        params["gcodeCmd"] = k2_gcode;
                        intercepted        = true;
                    } else {
                        BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent: unsupported gcode_line: " << gcode;
                    }
                }
            } else if (command == "set_extrusion_length") {
                // Orca extruder jog (E +/- 10mm) -> K2 relative extrusion gcode.
                const int length   = print["length"].get<int>();
                params["gcodeCmd"] = "M83\nG0 E" + std::to_string(length) + " F900";
                intercepted        = true;
            } else if (command == "ams_change_filament") {
                // Bambu AMS load/unload -> K2 CFS feedInOrOut. The UI publishes
                // contiguous AMS indices, while K2 firmware requires raw box.id.
                const int ams_index        = print["ams_id"].get<int>();
                const auto firmware_box_id = firmware_box_id_for_ams_index(ams_index, connection, connection_epoch);
                if (!firmware_box_id) {
                    BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent: no firmware CFS box ID for AMS index " << ams_index;
                    return BAMBU_NETWORK_ERR_INVALID_RESULT;
                }
                const int target      = print["target"].get<int>();
                params["feedInOrOut"] = {
                    {"boxId", *firmware_box_id},
                    {"materialId", print["slot_id"].get<int>()},
                    {"isFeed", target == 255 ? 0 : 1},
                };
                intercepted = true;
            } else if (command == "ams_filament_setting") {
                // Bambu tray material/color/temp edit -> K2 CFS modifyMaterial.
                // UI: ams_id=CFS box, slot_id=tray, tray_color="RRGGBBAA",
                // tray_type="PLA", temps in degC. K2 wants modifyMaterial with
                // color in its 8-char "#0RRGGBB" form (see boxsInfo parse).
                const int ams_index        = print["ams_id"].get<int>();
                const auto firmware_box_id = firmware_box_id_for_ams_index(ams_index, connection, connection_epoch);
                if (!firmware_box_id) {
                    BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent: no firmware CFS box ID for AMS index " << ams_index;
                    return BAMBU_NETWORK_ERR_INVALID_RESULT;
                }
                const int slot_id             = print["slot_id"].get<int>();
                const std::string tray_type   = print.value("tray_type", std::string());
                const std::string tray_vendor = print.value("tray_vendor", std::string());
                const std::string tray_name   = print.value("tray_name", std::string());
                std::string c                 = print.value("tray_color", std::string());
                if (c.size() >= 6)
                    c = "#" + c.substr(0, 6);
                else
                    c = "#FFFFFF";
                const std::string k2_color = c.substr(0, 1) + "0" + c.substr(1);
                params["modifyMaterial"]   = {
                    {"boxId", *firmware_box_id},
                    {"id", slot_id},
                    {"boxType", 0},
                    {"rfid", ""},
                    {"type", tray_type},
                    {"vendor", tray_vendor},
                    {"name", tray_name},
                    {"color", k2_color},
                    {"minTemp", print.value("nozzle_temp_min", 0.0) + 1e-8},
                    {"maxTemp", print.value("nozzle_temp_max", 0.0) + 1e-8},
                    {"pressure", 0},
                };
                intercepted = true;
                // Re-query boxsInfo after the edit lands so the tray display
                // refreshes immediately (K2 pushes no box state changes).
                refresh_filament         = true;
                modified_cfs_slot        = std::make_pair(*firmware_box_id, slot_id);
                modified_cfs_material_id = cfs_slot_cache_id_from_ams_request(print.value("setting_id", std::string()),
                                                                              print.value("tray_info_idx", std::string()));
                modified_cfs_vendor      = tray_vendor;
                modified_cfs_name        = tray_name;
                modified_cfs_type        = tray_type;
            }
            }

        if (!intercepted) {
            return recognized_k2_command ? BAMBU_NETWORK_ERR_INVALID_RESULT :
                                           MoonrakerPrinterAgent::send_message_to_printer(dev_id, json_str, qos, flag);
            }

        if (connection.info.dev_id != dev_id || connection.info.dev_ip.empty() || !is_current_connection(connection, connection_epoch)) {
            BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent: refusing control for stale or incomplete connection";
            return BAMBU_NETWORK_ERR_INVALID_RESULT;
        }

        DynamicPrintConfig cfg;
        cfg.set_key_value("print_host", new ConfigOptionString("http://" + connection.info.dev_ip));
        cfg.set_key_value("print_host_webui", new ConfigOptionString(""));
        cfg.set_key_value("printhost_cafile", new ConfigOptionString(""));
        cfg.set_key_value("printhost_port", new ConfigOptionString(""));
        cfg.set_key_value("printhost_apikey", new ConfigOptionString(connection.info.api_key));
        cfg.set_key_value("printhost_ssl_ignore_revoke", new ConfigOptionBool(false));

        CrealityPrint host(&cfg);
        const nlohmann::json command = {{"method", "set"}, {"params", params}};
        BOOST_LOG_TRIVIAL(info) << "CrealityPrintAgent: -> " << params.dump();
        if (host.send_control(command.dump())) {
            if (!is_current_connection(connection, connection_epoch)) {
                BOOST_LOG_TRIVIAL(debug) << "CrealityPrintAgent: discarding control response from stale connection";
                return BAMBU_NETWORK_ERR_INVALID_RESULT;
        }
            if (requested_box_temp_target)
                m_box_temp_target.store(*requested_box_temp_target);
            if (modified_cfs_slot)
                update_cfs_slot_material_id(modified_cfs_slot->first, modified_cfs_slot->second, modified_cfs_material_id,
                                            modified_cfs_vendor, modified_cfs_name, modified_cfs_type, connection, connection_epoch);
            if (refresh_filament)
                fetch_filament_info(dev_id);
            return BAMBU_NETWORK_SUCCESS;
    }

        BOOST_LOG_TRIVIAL(error) << "CrealityPrintAgent: control command failed: " << params.dump();
        return BAMBU_NETWORK_ERR_INVALID_RESULT;
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent: unable to map control command: " << e.what();
        return recognized_k2_command ? BAMBU_NETWORK_ERR_INVALID_RESULT :
                                       MoonrakerPrinterAgent::send_message_to_printer(dev_id, json_str, qos, flag);
    }
}

CrealityPrintAgent::~CrealityPrintAgent()
{
    const ConnectionSnapshot connection       = get_connection_snapshot();
    const unsigned long long connection_epoch = m_connection_epoch.load(std::memory_order_acquire);
    deactivate_material_cache_connection({connection.info.dev_ip, connection.info.dev_id, connection.generation, connection_epoch});
    m_connection_active.store(false, std::memory_order_release);
    if (m_firmware_box_ids_state)
        m_firmware_box_ids_state->connection_active.store(false, std::memory_order_release);
    stop_telemetry();
    clear_firmware_box_ids();
}

int CrealityPrintAgent::connect_printer(const PrinterConnectionParams& params)
{
    // Preserve the base class's invalid-argument behavior without destroying a
    // still-valid session.
    if (params.dev_id.empty() || params.host.empty())
        return MoonrakerPrinterAgent::connect_printer(params);
    const ConnectionSnapshot previous_connection       = get_connection_snapshot();
    const unsigned long long previous_connection_epoch = m_connection_epoch.load(std::memory_order_acquire);
    deactivate_material_cache_connection(
        {previous_connection.info.dev_ip, previous_connection.info.dev_id, previous_connection.generation, previous_connection_epoch});

    // Invalidate CFS work before the base class changes its connection
    // generation. This closes the interval in which a prior worker could still
    // observe the old base snapshot and start telemetry for its endpoint.
    if (m_firmware_box_ids_state)
        m_firmware_box_ids_state->connection_active.store(false, std::memory_order_release);
    m_connection_active.store(false, std::memory_order_release);
    const unsigned long long connection_epoch = m_connection_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (m_firmware_box_ids_state)
        m_firmware_box_ids_state->active_connection_epoch.store(connection_epoch, std::memory_order_release);
    stop_telemetry();
    clear_firmware_box_ids();

    const int result = MoonrakerPrinterAgent::connect_printer(params);
    if (result == BAMBU_NETWORK_SUCCESS) {
        const ConnectionSnapshot active_connection = get_connection_snapshot();
        activate_material_cache_connection(
            {active_connection.info.dev_ip, active_connection.info.dev_id, active_connection.generation, connection_epoch});
        m_firmware_box_ids_state->connection_active.store(true, std::memory_order_release);
        m_connection_active.store(true, std::memory_order_release);
    }
    return result;
}

int CrealityPrintAgent::disconnect_printer()
{
    const ConnectionSnapshot previous_connection       = get_connection_snapshot();
    const unsigned long long previous_connection_epoch = m_connection_epoch.load(std::memory_order_acquire);
    deactivate_material_cache_connection(
        {previous_connection.info.dev_ip, previous_connection.info.dev_id, previous_connection.generation, previous_connection_epoch});
    // A stopped or replaced connection owns neither its telemetry state nor CFS
    // firmware IDs. Invalidate first so an in-flight worker cannot restore them.
    if (m_firmware_box_ids_state)
        m_firmware_box_ids_state->connection_active.store(false, std::memory_order_release);
    m_connection_active.store(false, std::memory_order_release);
    const unsigned long long connection_epoch = m_connection_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (m_firmware_box_ids_state)
        m_firmware_box_ids_state->active_connection_epoch.store(connection_epoch, std::memory_order_release);
    stop_telemetry();
    clear_firmware_box_ids();
    return MoonrakerPrinterAgent::disconnect_printer();
}

bool CrealityPrintAgent::print_uploaded_file(const PrintParams& params, const std::string& filename)
{
    const ConnectionSnapshot connection = get_connection_snapshot();
    if (connection.info.dev_ip.empty() || (!params.dev_id.empty() && connection.info.dev_id != params.dev_id))
        return false;

    DynamicPrintConfig cfg;
    cfg.set_key_value("print_host", new ConfigOptionString("http://" + connection.info.dev_ip));
    cfg.set_key_value("print_host_webui", new ConfigOptionString(""));
    cfg.set_key_value("printhost_cafile", new ConfigOptionString(""));
    cfg.set_key_value("printhost_port", new ConfigOptionString(""));
    cfg.set_key_value("printhost_apikey", new ConfigOptionString(connection.info.api_key));
    cfg.set_key_value("printhost_ssl_ignore_revoke", new ConfigOptionBool(false));

    // A CFS job must carry its tool-to-slot mapping: without colorMatch and
    // multiColorPrint the firmware treats every tool as the external spool and
    // stops at the first filament runout check. Build the same tab-delimited
    // entries the PrintHost send dialog hands to CrealityPrint.
    std::map<std::string, std::string> extended_info;
    extended_info["enableSelfTest"] = "0";
    if (!params.ams_mapping_info.empty()) {
        try {
            const nlohmann::json mapping = nlohmann::json::parse(params.ams_mapping_info);
            int                  tool    = 0;
            for (const auto& item : mapping) {
                const int tray = item.value("ams", -1);
                if (tray >= 0) {
                    std::string color = item.value("targetColor", std::string());
                    if (color.empty())
                        color = item.value("sourceColor", std::string());
                    if (!color.empty() && color[0] != '#')
                        color.insert(color.begin(), '#');
                    if (color.size() == 9)
                        color.resize(7); // #RRGGBBAA
                    else if (color.size() == 8 && color[1] == '0')
                        color = "#" + color.substr(2); // #0RRGGBB
                    // CFS tray ids run ams * 4 + slot; firmware boxes start at 1 and
                    // box 0 is the external spool holder.
                    const int box  = tray >= 250 ? 0 : tray / 4 + 1;
                    const int slot = tray >= 250 ? 0 : tray % 4;
                    extended_info["colorMatch_" + std::to_string(tool)] = "T1" + std::string(1, static_cast<char>('A' + tool)) + "\t" +
                                                                          item.value("filamentType", std::string()) + "\t" + color + "\t" +
                                                                          std::to_string(box) + "\t" + std::to_string(slot);
                    BOOST_LOG_TRIVIAL(info) << "CrealityPrintAgent: " << extended_info["colorMatch_" + std::to_string(tool)];
                }
                ++tool;
            }
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent: cannot parse ams_mapping_info: " << e.what();
        }
    }

    CrealityPrint host(&cfg);
    wxString     error;
    // CrealityPrint::start_print resolves the path the printer actually lists the
    // upload at, then sends colorMatch/multiColorPrint over the CuraPrint socket
    // (a plain opGcodeFile when the job maps no CFS slot).
    if (!host.start_print_file(filename, error, extended_info)) {
        BOOST_LOG_TRIVIAL(error) << "CrealityPrintAgent: start print failed: " << error.ToStdString();
        return false;
    }
    return true;
}

void CrealityPrintAgent::on_connection_established()
{
    const ConnectionSnapshot connection       = get_connection_snapshot();
    const unsigned long long connection_epoch = m_connection_epoch.load(std::memory_order_acquire);
    if (!is_current_connection(connection, connection_epoch))
        return;
    // Status pushes drive MachineObject::is_info_ready(); a pull-mode printer that only
    // publishes on request would leave the send dialogs waiting for a push that never comes.
    if (CrealityPrint::model_supports_multi_color(connection.info.model_id))
        start_telemetry(connection, connection_epoch);
}

void CrealityPrintAgent::start_telemetry(const ConnectionSnapshot& connection, unsigned long long connection_epoch)
{
    if (!is_current_connection(connection, connection_epoch))
        return;

    std::lock_guard<std::mutex> lifecycle_lock(m_telemetry_lifecycle_mutex);
    if (!is_current_connection(connection, connection_epoch))
        return;
    if (m_telemetry_started.load(std::memory_order_acquire) && m_telemetry_dev_id == connection.info.dev_id &&
        m_telemetry_endpoint == connection.info.dev_ip && m_telemetry_connection_generation == connection.generation)
        return;

    m_telemetry_stop.store(true, std::memory_order_release);
    if (m_telemetry_thread.joinable())
        m_telemetry_thread.join();

    m_telemetry_dev_id                = connection.info.dev_id;
    m_telemetry_endpoint              = connection.info.dev_ip;
    m_telemetry_connection_generation = connection.generation;
    m_telemetry_stop.store(false, std::memory_order_release);
    m_telemetry_started.store(true, std::memory_order_release);
    BOOST_LOG_TRIVIAL(info) << "CrealityPrintAgent: starting telemetry for " << connection.info.dev_id << " at " << connection.info.dev_ip;
    m_telemetry_thread = std::thread([this, connection, connection_epoch] { run_telemetry(connection, connection_epoch); });
}

void CrealityPrintAgent::stop_telemetry()
{
    {
        std::lock_guard<std::mutex> lifecycle_lock(m_telemetry_lifecycle_mutex);
        m_telemetry_stop.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> abort_lock(m_telemetry_abort_mutex);
            if (m_telemetry_abort)
                m_telemetry_abort();
        }
        if (m_telemetry_thread.joinable())
            m_telemetry_thread.join();
        m_telemetry_started.store(false, std::memory_order_release);
        m_telemetry_dev_id.clear();
        m_telemetry_endpoint.clear();
        m_telemetry_connection_generation = 0;
    }

    // A disconnected printer must not retain an optimistic chamber target in
    // the next telemetry payload.
    m_box_temp_target.store(0);
    {
        std::lock_guard<std::mutex> lock(m_telemetry_mutex);
        m_telemetry_state = nlohmann::json::object();
    }
}

void CrealityPrintAgent::run_telemetry(ConnectionSnapshot connection, unsigned long long connection_epoch)
{
    const std::string& ip    = connection.info.dev_ip;
    const std::string ws_url = "ws://" + ip + ":9999";
    auto last_dispatch       = std::chrono::steady_clock::now();
    // The abort callback captures this session's socket on the stack. It must not outlive
    // that socket: stop_telemetry() would otherwise call into a destroyed stream.
    auto clear_abort = [this]() {
        std::lock_guard<std::mutex> abort_lock(m_telemetry_abort_mutex);
        m_telemetry_abort = nullptr;
    };

    while (!m_telemetry_stop.load(std::memory_order_acquire) && is_current_connection(connection, connection_epoch)) {
        try {
            net::io_context ioc;
            websocket::stream<beast::tcp_stream> ws{ioc};
            {
                tcp::resolver resolver{ioc};
                auto const results = resolver.resolve(ip, "9999");
                beast::get_lowest_layer(ws).connect(results);
            }
            ws.handshake(ip + ":9999", "/");

            if (!is_current_connection(connection, connection_epoch))
                break;
            {
                std::lock_guard<std::mutex> lock(m_telemetry_mutex);
                // Fresh connection: drop any state retained from a previous session.
                m_telemetry_state = nlohmann::json::object();
            }
            // A new session's first valid patch must be eligible for dispatch;
            // this remains gated by snapshot_pending, so silence cannot churn UI state.
            last_dispatch = std::chrono::steady_clock::now() - telemetry_dispatch_interval;
            BOOST_LOG_TRIVIAL(info) << "CrealityPrintAgent: telemetry connected to " << ws_url;

            {
                std::lock_guard<std::mutex> abort_lock(m_telemetry_abort_mutex);
                m_telemetry_abort = [&ws]() {
                    beast::error_code cancel_ec;
                    beast::get_lowest_layer(ws).socket().cancel(cancel_ec);
                };
            }

            beast::flat_buffer buffer;
            bool snapshot_pending      = false;
            unsigned int silence_ticks = 0;
            while (!m_telemetry_stop.load(std::memory_order_acquire) && is_current_connection(connection, connection_epoch)) {
                buffer.consume(buffer.size());
                // Each deadline is short enough for stop_telemetry() to join
                // promptly; three consecutive silent reads trigger reconnect.
                beast::get_lowest_layer(ws).expires_after(telemetry_read_deadline);
                beast::error_code ec;
                ioc.restart();
                ws.async_read(buffer, [&ec](beast::error_code error, std::size_t) { ec = error; });
                ioc.run();
                if (is_telemetry_read_timeout(ec)) {
                    ++silence_ticks;
                    // An expired silence window is a scheduler event, not a
                    // frame. It can flush a pending received frame, but must
                    // not synthesize a status update while nothing arrived.
                    const auto now = std::chrono::steady_clock::now();
                    if (snapshot_pending && now - last_dispatch >= telemetry_dispatch_interval) {
                        last_dispatch    = now;
                        snapshot_pending = false;
                        dispatch_telemetry(connection, connection_epoch);
                    }

                    if (telemetry_silence_timeout_exhausted(silence_ticks)) {
                        BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent: telemetry silent for "
                                                   << silence_ticks * telemetry_read_timeout_seconds << " seconds; reconnecting";
                        break;
                    }
                    continue;
                }
                if (ec) {
                    BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent: telemetry read error: " << ec.message();
                    break;
                }
                silence_ticks = 0;

                if (buffer.size() != 0) {
                    try {
                        const auto data   = buffer.data();
                        const auto* begin = static_cast<const char*>(data.data());
                        auto frame        = nlohmann::json::parse(begin, begin + data.size());
                        if (frame.is_object() && !frame.empty() && is_current_connection(connection, connection_epoch)) {
                            std::lock_guard<std::mutex> lock(m_telemetry_mutex);
                            // Top-level key patch: missing keys mean "unchanged", so merge,
                            // never replace.
                            m_telemetry_state.update(frame);
                            snapshot_pending = true;
                        }
                    } catch (const std::exception& e) {
                        BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent: bad telemetry frame: " << e.what();
                    }
                }

                const auto now = std::chrono::steady_clock::now();
                if (snapshot_pending && now - last_dispatch >= telemetry_dispatch_interval) {
                    last_dispatch    = now;
                    snapshot_pending = false;
                    dispatch_telemetry(connection, connection_epoch);
                }
            }

            beast::error_code close_ec;
            ws.close(websocket::close_code::normal, close_ec);
            BOOST_LOG_TRIVIAL(info) << "CrealityPrintAgent: telemetry disconnected from " << ws_url;
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(warning) << "CrealityPrintAgent: telemetry error: " << e.what();
        }
        clear_abort();
        if (!m_telemetry_stop.load(std::memory_order_acquire) && is_current_connection(connection, connection_epoch))
            std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    clear_abort();
    BOOST_LOG_TRIVIAL(info) << "CrealityPrintAgent: telemetry stopped";
}

void CrealityPrintAgent::dispatch_telemetry(const ConnectionSnapshot& connection, unsigned long long connection_epoch)
{
    if (!is_current_connection(connection, connection_epoch))
        return;
    nlohmann::json payload;
    {
        std::lock_guard<std::mutex> lock(m_telemetry_mutex);
        const auto& s    = m_telemetry_state;
        payload["print"] = nlohmann::json::object();

        // The send-to-storage dialog gates on these two. K2 uploads land in its internal
        // storage, and DevStorage::ParseV1_0 reads a missing "sdcard" as no card at all,
        // so both have to be present in every telemetry frame.
        payload["print"]["sdcard"]             = true;
        payload["print"]["support_send_to_sd"] = true;

        // Only emit fields whose source key is actually present in the latest
        // frame; a missing key means "not reported", not zero.
        auto put_float = [&](const char* src, const char* dst) {
            auto it = s.find(src);
            if (it == s.end())
                return;
            // K2 may report temperature fields either as a scalar or as an
            // array of {"value": n} objects (cloud-style). Unwrap the latter.
            nlohmann::json v = *it;
            if (v.is_array() && !v.empty() && v[0].is_object() && v[0].contains("value"))
                v = v[0]["value"];
            if (auto f = k2_to_float(v))
                payload["print"][dst] = *f;
        };
        put_float("nozzleTemp", "nozzle_temper");
        put_float("targetNozzleTemp", "nozzle_target_temper");
        put_float("bedTemp0", "bed_temper");
        put_float("targetBedTemp0", "bed_target_temper");
        const bool supports_chamber_temperature_control = supports_chamber_temperature_control_model_id(connection.info.model_id);
        if (supports_chamber_temperature_control) {
            put_float("boxTemp", "chamber_temper");
            // The K2 firmware's targetBoxTemp value is unreliable, so emit the
            // acknowledged optimistic target instead. Zero explicitly clears a
            // previously selected target.
            payload["print"]["ctt"] = m_box_temp_target.load();
        }

        // K2 exposes independent parts, auxiliary, and chamber fan channels.
        // Publish both capability flags so DevFan can preserve the distinction.
        payload["print"]["support_aux_fan"]     = true;
        payload["print"]["support_chamber_fan"] = true;
        auto fan_pwm                            = [&](const char* on_key, const char* pct_key) -> int {
            auto it = s.find(on_key);
            if (it == s.end())
                return 0;
            const bool on = (it->is_boolean() && it->get<bool>()) || (it->is_number() && it->get<int>() > 0);
            if (!on)
                return 0;
            auto p     = s.find(pct_key);
            double pct = 0.0;
            if (p != s.end()) {
                if (p->is_number())
                    pct = p->get<double>();
                else if (auto f = k2_to_float(*p))
                    pct = *f;
            }
            return static_cast<int>(std::round(pct * 2.55));
        };
        const int cooling             = fan_pwm("fan", "modelFanPct");
        const int big1                = fan_pwm("fanCase", "caseFanPct");
        const int big2                = fan_pwm("fanAuxiliary", "auxiliaryFanPct");
        const bool fan_state_reported = s.find("fan") != s.end() || s.find("fanCase") != s.end() || s.find("fanAuxiliary") != s.end();
        if (fan_state_reported) {
            const uint32_t gear = static_cast<uint32_t>(cooling & 0xFF) | (static_cast<uint32_t>(big1 & 0xFF) << 8) |
                                  (static_cast<uint32_t>(big2 & 0xFF) << 16);
            // Explicitly publish zero when all channels are off; otherwise the
            // UI retains the previous non-zero fan_gear value indefinitely.
            payload["print"]["fan_gear"] = gear;
        }

        if (auto it = s.find("lightSw"); it != s.end()) {
            int sw = 0;
            if (it->is_number())
                sw = it->get<int>();
            else if (it->is_boolean())
                sw = it->get<bool>() ? 1 : 0;
            else if (it->is_string()) {
                const std::string str = it->get<std::string>();
                if (str == "on" || str == "1" || str == "true")
                    sw = 1;
            }
            payload["print"]["lights_report"] = nlohmann::json::array(
                {nlohmann::json{{"node", "chamber_light"}, {"mode", sw > 0 ? "on" : "off"}}});
        }

        // Only K2 Plus (F008) and K2 Pro (F012) expose heated-chamber controls.
        // Other CFS-capable K2-family models must not receive the edit capability.
        if (supports_chamber_temperature_control) {
            payload["print"]["support_chamber"]                 = true;
            payload["print"]["support_chamber_temp_display"]    = true;
            payload["print"]["support_chamber_temp_edit"]       = true;
            payload["print"]["support_chamber_temp_edit_range"] = nlohmann::json::array({0, 60});
        }

        // Identify the printer so the fan panel resolves real channel names from
        // resources/printers/K2*.json (模型风扇/机箱风扇/辅助风扇) instead of the
        // Bambu fallback names (Parts/Aux/Exhaust). The type also drives the
        // Do not overwrite MachineObject::printer_type with the human-readable
        // K2 model name. DeviceManager treats this field as a resource/config
        // key; "K2 Pro" is not one and causes _parse_printer_type to reject
        // every telemetry frame. The existing machine preset already carries
        // the correct printer type.

        // K2 firmware exposes no runtime nozzle fields, so the Printer Parts
        // dialog (PrinterPartsDialog) would show Unknown nozzle. K2 series ships
        // stock with a 0.4 mm hardened-steel nozzle -- declare it so the dialog
        // shows Hardened Steel / 0.4 mm.
        payload["print"]["nozzle_diameter"] = "0.4";
        payload["print"]["nozzle_type"]     = "hardened_steel";
    }

    if (!payload["print"].empty() && is_current_connection(connection, connection_epoch)) {
        // Key fix: Orca's parse_json only parses temperature fields inside the
        // `command == "push_status"` branch (DeviceManager.cpp). Our telemetry
        // frames are plain state snapshots without a command key, so the whole
        // temperature block was skipped and the UI always saw 0 degC.
        payload["print"]["command"] = "push_status";
        dispatch_message(connection.info.dev_id, payload.dump());
    }
}

} // namespace Slic3r
