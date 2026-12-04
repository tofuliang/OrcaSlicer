#ifndef __CREALITY_PRINT_AGENT_HPP__
#define __CREALITY_PRINT_AGENT_HPP__

#include "IPrinterAgent.hpp"
#include "MoonrakerPrinterAgent.hpp"
#include "bambu_networking.hpp"
#include <boost/system/error_code.hpp>

#include <functional>
#include <string>
#include <vector>
#include <atomic>
#include <chrono>
#include <map>
#include <optional>
#include <memory>
#include <mutex>
#include <thread>
#include <nlohmann/json.hpp>

namespace Slic3r {

class PresetCollection;

// A material definition persisted by the K2 printer and returned by reqMaterials.
struct K2Material
{
    std::string id;
    std::string vendor;
    std::string name;
    std::string type;
    int min_temp = 0;
    int max_temp = 0;
};
// Identifies the one live connection permitted to use a cached K2 material
// library. An endpoint alone is unsafe because DHCP/IP reuse can point it at a
// different printer.
struct K2MaterialCacheBinding
{
    std::string endpoint;
    std::string dev_id;
    unsigned long long connection_generation = 0;
    unsigned long long connection_epoch      = 0;
};

// Filament sync for Creality K-series printers with CFS.
//
// Inherits MoonrakerPrinterAgent for all communication / certificates / discovery /
// binding / print-job operations. Overrides fetch_filament_info() to query the
// K-series CFS over its port-9999 WebSocket, convert each loaded slot to an
// AmsTrayData entry, and publish via the base-class build_ams_payload() — the
// same shape used by QidiPrinterAgent and SnapmakerPrinterAgent.
//
// Model detection delegated to CrealityPrint::supports_multi_color_print() (PR #13291).
// For non-CFS K-series boards or when the WS query fails, falls back to the base
// MoonrakerPrinterAgent behaviour.

class CrealityPrintAgent final : public MoonrakerPrinterAgent
{
public:
    struct CFSSlot
    {
        int         box_id  = 0;   // CFS unit index (0 for first box, 1 for chained second box)
        int         slot_id = 0;   // Slot index within the box (0..3)
        std::string color_hex;     // "#RRGGBB"
        std::string filament_type; // "PLA", "ABS", "PETG", ... or "" if the printer cannot name the spool
        std::string brand_name;    // "Hyper PLA", ... or ""
        std::string vendor;        // "Creality", "eSUN", or "" if unknown
    };
    // A connection-bound CFS tray selection. The cached material ID is usable
    // only while this same connection's firmware reports exactly this spool
    // metadata. It may be either a persisted k2material ID or a local preset
    // setting_id written by modifyMaterial.
    struct CFSSlotMaterialCacheEntry
    {
        std::string vendor;
        std::string name;
        std::string type;
        std::string material_id;
    };

    // Environment readings belong to the CFS box, not to a spool, so they survive
    // a box whose slots are all empty.
    struct CFSBox
    {
        int box_id            = 0;     // UI AMS index, matches CFSSlot::box_id
        int firmware_box_id   = -1;    // raw box.id required by K2 CFS commands
        int   humidity_percent  = -1;  // CFS box humidity %, -1 = unknown
        float box_temperature   = -1.0f; // CFS box temperature degC, -1 = unknown
    };

    explicit CrealityPrintAgent(std::string log_dir);
    ~CrealityPrintAgent() override;

    static AgentInfo get_agent_info_static();
    AgentInfo        get_agent_info() override { return get_agent_info_static(); }

    bool fetch_filament_info(std::string dev_id, FilamentSyncMode sync_mode = FilamentSyncMode::pull) override;
    int connect_printer(const PrinterConnectionParams& params) override;
    bool fetch_device_info(const std::string& base_url,
                           const std::string& api_key,
                           MoonrakerDeviceInfo& info,
                           std::string& error,
                           const std::function<bool()>& cancelled) const override;
    int send_message_to_printer(std::string dev_id, std::string json_str, int qos, int flag) override;
    int disconnect_printer() override;
    // K2 firmware uploads to /upload/<file> and does not implement Moonraker's
    // /server/files/directory, so its free space is unknown rather than absent.
    bool queries_free_space() const override { return false; }

    // Parse the boxsInfo JSON returned by CrealityPrint::query_boxes_info() into
    // a flat list of loaded slots, plus one entry per CFS box the printer reports.
    static bool parse_cfs_response(const std::string& response, std::vector<CFSSlot>& slots, std::vector<CFSBox>& boxes, std::string& error);

    // Strip PLA/PETG/... subtype suffixes ("PLA Silk", "PLA+", "ABS Pro") to base
    // type so the preset_bundle->filaments.filament_id_by_type() lookup succeeds.
    static std::string normalize_filament_type(const std::string& filament_type);
    static std::string match_filament_preset(const PresetCollection& filaments,
                                             const std::string&      vendor,
                                             const std::string&      brand_name,
                                             const std::string&      base_type);
    static bool parse_materials_response(const std::string& response, std::vector<K2Material>& materials, std::string& error);
    // Returns true only when both bindings name the exact same live connection.
    // This is intentionally stronger than an endpoint comparison: DHCP/IP reuse
    // must not make another printer eligible for this library snapshot.
    static bool material_cache_binding_matches(const K2MaterialCacheBinding& lhs, const K2MaterialCacheBinding& rhs);
    // Returns the last valid snapshot for the currently active connection at
    // this endpoint without network I/O.
    static std::vector<K2Material> get_cached_materials_for_ip(const std::string& ip);
    // K2 boxsInfo omits material base.id. Resolve an exact current library
    // identity first; only then restore a cached selection when the current
    // slot metadata matches exactly. A complete unknown remains unselected.
    static std::string resolve_cfs_tray_info_idx(const CFSSlotMaterialCacheEntry* cached_material,
                                                 const std::vector<K2Material>& materials,
                                                 const CFSSlot& slot);
    // Produces the opaque persisted setting identity for a printer material.
    // Firmware can reuse base.id, so all four base fields are encoded. The
    // v1 format hex-encodes every byte, making each field unambiguous even
    // when firmware strings contain a delimiter.
    static std::string k2_material_setting_id(const K2Material& material);
    // ams_filament_setting carries setting_id for modern local presets and
    // tray_info_idx for legacy firmware. A local setting_id is authoritative;
    // tray_info_idx is retained only when setting_id is absent.
    static std::string cfs_slot_cache_id_from_ams_request(const std::string& setting_id, const std::string& legacy_tray_info_idx);
    static std::string match_k2_material(const std::vector<K2Material>& materials,
                                         const std::string& vendor,
                                         const std::string& name,
                                         const std::string& type);
    // Uses connection-level printer identity, not mutable telemetry state.
    static bool is_k2_plus_model_id(const std::string& model_id);
    // Only the heated-chamber K2 Plus/Pro models expose chamber controls.
    static bool supports_chamber_temperature_control_model_id(const std::string& model_id);
    // The Beast tcp_stream deadline reports beast::error::timeout for an
    // asynchronous WebSocket read on every supported platform.
    static bool is_telemetry_read_timeout(const boost::system::error_code& error);
    // Returns true once the connection has been silent for three telemetry
    // ticks, so a half-open reader cannot remain alive forever.
    static bool telemetry_silence_timeout_exhausted(unsigned int elapsed_silence_ticks);

private:
    void on_connection_established() override;
    bool upload_gcode(const std::string& local_path,
                      const std::string& filename,
                      const std::string& base_url,
                      const std::string& api_key,
                      OnUpdateStatusFn update_fn,
                      WasCancelledFn cancel_fn) override;
    // Persistent telemetry reader: subscribes to the K2 CuraPrint WebSocket
    // (ws://<ip>:9999) and pushes nozzle/bed/chamber/light readings into the
    // standard MachineObject::parse_json("lan", ...) pipeline via
    // dispatch_message(). Runs on its own thread; m_telemetry_state is guarded
    // by m_telemetry_mutex.
    void start_telemetry(const ConnectionSnapshot& connection, unsigned long long connection_epoch);
    void stop_telemetry();
    void run_telemetry(ConnectionSnapshot connection, unsigned long long connection_epoch);
    void dispatch_telemetry(const ConnectionSnapshot& connection, unsigned long long connection_epoch);
    bool is_current_connection(const ConnectionSnapshot& connection, unsigned long long connection_epoch) const;
    struct FirmwareBoxIdsState;
    static void update_firmware_box_ids(const std::shared_ptr<FirmwareBoxIdsState>& state,
                                        const std::vector<CFSBox>& boxes,
                                        const std::vector<CFSSlot>& slots,
                                        const ConnectionSnapshot& connection,
                                        unsigned long long connection_epoch);
    std::vector<K2Material> get_materials_for_connection(const ConnectionSnapshot& connection,
                                                         unsigned long long connection_epoch,
                                                         bool& material_library_is_live);
    static void activate_material_cache_connection(const K2MaterialCacheBinding& binding);
    static void deactivate_material_cache_connection(const K2MaterialCacheBinding& binding);
    static void store_materials_for_connection(const K2MaterialCacheBinding& binding, std::vector<K2Material> materials);
    static std::vector<K2Material> get_cached_materials_for_connection(const K2MaterialCacheBinding& binding);
    void clear_firmware_box_ids();
    std::optional<int> firmware_box_id_for_ams_index(int ams_index,
                                                     const ConnectionSnapshot& connection,
                                                     unsigned long long connection_epoch) const;
    void update_cfs_slot_material_id(int firmware_box_id,
                                     int slot_id,
                                     const std::string& material_id,
                                     const std::string& vendor,
                                     const std::string& name,
                                     const std::string& type,
                                     const ConnectionSnapshot& connection,
                                     unsigned long long connection_epoch);
    std::string resolve_cfs_slot_tray_info_idx(int firmware_box_id,
                                               int slot_id,
                                               const std::vector<K2Material>& materials,
                                               const CFSSlot& slot,
                                               const ConnectionSnapshot& connection,
                                               unsigned long long connection_epoch,
                                               bool material_library_is_live);

    std::thread m_telemetry_thread;
    std::atomic<bool> m_telemetry_stop{true};
    std::atomic<bool> m_telemetry_started{false};
    std::mutex m_telemetry_lifecycle_mutex;
    std::mutex m_telemetry_mutex;
    nlohmann::json m_telemetry_state; // retained merged state
    std::string m_telemetry_dev_id;
    std::string m_telemetry_endpoint;
    unsigned long long m_telemetry_connection_generation = 0;
    std::atomic<unsigned long long> m_connection_epoch{0};
    std::atomic<bool> m_connection_active{false};
    std::shared_ptr<FirmwareBoxIdsState> m_firmware_box_ids_state;

    std::atomic<int> m_box_temp_target{0}; // optimistic chamber target
    // (K2 firmware acks a stale/zero targetBoxTemp; we trust what we asked for)
};

} // namespace Slic3r

#endif
