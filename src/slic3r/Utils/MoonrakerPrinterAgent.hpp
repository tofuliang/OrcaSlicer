#ifndef __MOONRAKER_PRINTER_AGENT_HPP__
#define __MOONRAKER_PRINTER_AGENT_HPP__

#include "IPrinterAgent.hpp"
#include "bambu_networking.hpp"

#include <functional>
#include <chrono>
#include <cstdint>
#include <atomic>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>
#include <vector>

namespace Slic3r {
class AppConfig;
class ICloudServiceAgent;
class PresetBundle;
}

namespace Slic3r {

// Forward declared (defined in GUI/DeviceCore/DevDefs.h) so that every printer
// agent translation unit does not have to pull in the GUI device-core headers.
enum DevAmsType : int;

class MoonrakerPrinterAgent : public IPrinterAgent
{
public:
    explicit MoonrakerPrinterAgent(std::string log_dir);
    ~MoonrakerPrinterAgent() override;

    static AgentInfo get_agent_info_static();
    AgentInfo get_agent_info() override { return get_agent_info_static(); }

    // Cloud Agent Dependency
    void set_cloud_agent(std::shared_ptr<ICloudServiceAgent> cloud) override;

    // Communication
    int send_message(std::string dev_id, std::string json_str, int qos, int flag) override;
    int connect_printer(const PrinterConnectionParams& params) override;
    int disconnect_printer() override;
    int send_message_to_printer(std::string dev_id, std::string json_str, int qos, int flag) override;

    // Discovery
    bool start_discovery(bool start, bool sending) override;

    // Binding
    int bind_detect(std::string dev_ip, std::string sec_link, detectResult& detect) override;
    int bind(std::string dev_ip,
             std::string dev_id,
             std::string dev_model,
             std::string sec_link,
             std::string timezone,
             bool improved,
             OnUpdateStatusFn update_fn) override;
    int unbind(std::string dev_id) override;
    int request_bind_ticket(std::string* ticket) override;
    int get_hms_snapshot(std::string dev_id, std::string file_name, std::function<void(std::string, int)> callback) override;
    int set_server_callback(OnServerErrFn fn) override;

    // Machine Selection
    std::string get_user_selected_machine() override;
    int set_user_selected_machine(std::string dev_id) override;

    // Print Job Operations
    int start_print(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn, OnWaitFn wait_fn) override;
    int start_local_print_with_record(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn, OnWaitFn wait_fn) override;
    int start_send_gcode_to_sdcard(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn, OnWaitFn wait_fn) override;
    int start_local_print(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn) override;
    int start_sdcard_print(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn) override;

    // Callbacks
    int set_on_ssdp_msg_fn(OnMsgArrivedFn fn) override;
    int set_on_printer_connected_fn(OnPrinterConnectedFn fn) override;
    int set_on_subscribe_failure_fn(GetSubscribeFailureFn fn) override;
    int set_on_message_fn(OnMessageFn fn) override;
    int set_on_user_message_fn(OnMessageFn fn) override;
    int set_on_local_connect_fn(OnLocalConnectedFn fn) override;
    int set_on_local_message_fn(OnMessageFn fn) override;
    int set_queue_on_main_fn(QueueOnMainFn fn) override;

    // Pull-mode agent (on-demand filament sync)
    FilamentSyncMode get_filament_sync_mode() const override { return FilamentSyncMode::pull; }
    // Uploads go over HTTP, whose auth is validated by the real transfer
    bool requires_upload_check() const override { return false; }
    bool fetch_filament_info(std::string dev_id, FilamentSyncMode sync_mode = FilamentSyncMode::pull) override;

    // JSON helper methods
    static std::string safe_json_string(const nlohmann::json& obj, const char* key);
    static int safe_json_int(const nlohmann::json& obj, const char* key);
    static std::string safe_array_string(const nlohmann::json& arr, int idx);
    static int safe_array_int(const nlohmann::json& arr, int idx);

protected:
    struct MoonrakerDeviceInfo
    {
        std::string dev_id;
        std::string dev_ip;
        std::string api_key;
        std::string base_url;
        std::string model_id;
        std::string model_name;
        std::string dev_name;
        std::string version;
        std::string klippy_state;
        bool use_ssl = false;
    } device_info;
    struct ConnectionState
    {
        std::atomic<unsigned long long> generation{0};
    };

    // Copied when the stream starts, so changes apply to the next start_status_stream(). A connection's retries read
    // reconnect_delay directly.
    struct StatusStreamTimings
    {
        std::chrono::milliseconds handshake{std::chrono::seconds(10)};      // Opening and closing handshakes
        std::chrono::milliseconds close{std::chrono::seconds(1)};           // Wait for the close frame's answer before dropping the socket
        std::chrono::milliseconds idle{std::chrono::seconds(30)};           // Silence before giving up, with a ping every half of it
        std::chrono::milliseconds heartbeat{std::chrono::seconds(10)};      // Silence before the cached status is sent again
        std::chrono::milliseconds reconnect_delay{std::chrono::seconds(1)}; // First wait, doubling per consecutive failure up to 32x
        std::chrono::milliseconds storage_check{std::chrono::seconds(30)};  // How often the free space of the gcodes root is re-read
    } ws_timings;

    // Immutable copy of the connection a pull-mode request was started for. The
    // payload transaction revalidates it before committing, so a reconnect cannot
    // publish data for the printer that was previously selected.
    struct ConnectionSnapshot
    {
        MoonrakerDeviceInfo info;
        std::shared_ptr<ConnectionState> state;
        unsigned long long generation = 0;
    };

    ConnectionSnapshot get_connection_snapshot() const;

    // Tray data for AMS payload building
    struct AmsTrayData
    {
        int slot_index    = 0; // 0-based slot index
        bool has_filament = false;
        std::string tray_type;                // Material type (e.g., "PLA", "ASA")
        std::string tray_vendor;              // Firmware material vendor/brand
        std::string tray_name;                // Firmware material name
        std::string tray_color;               // Raw color (#RRGGBB, 0xRRGGBB, or RRGGBBAA)
        std::vector<std::string> tray_colors; // Optional: every color of a multi-color spool, in order (same formats).
                                              // Used when it holds two or more; otherwise tray_color is the only one.
        bool colors_gradient = false;         // With tray_colors: blend them as a gradient instead of drawing segments
        std::string tray_info_idx;            // Filament ID (optional)
        int bed_temp          = 0;            // Optional
        int nozzle_temp       = 0;            // Optional
        int humidity_percent  = -1;           // CFS box humidity %, -1 = unknown
        float box_temperature = -1.0f;        // CFS box temperature degC, -1 = unknown
    };

    void build_ams_payload(int ams_count, int max_lane_index, const std::vector<AmsTrayData>& trays);
    // Unit name shown for a filament system; empty keeps the default AMS Lite label.
    virtual std::string ams_unit_name(int /*ams_id*/) const { return {}; }
    // Whether the printer answers Moonraker's /server/files/directory for the gcodes root.
    // A printer that accepts uploads without implementing the directory listing cannot
    // report free space, and must not be treated as having no storage.
    virtual bool queries_free_space() const { return true; }
    // Called on the connection worker once the printer answered and the connection is
    // published as connected, so device_info (including model_id) is populated by then.
    virtual void on_connection_established() {}
    void build_ams_payload(int ams_count, int max_lane_index, const std::vector<AmsTrayData>& trays, DevAmsType ams_type);
    void build_ams_payload(int ams_count,
                           int max_lane_index,
                           const std::vector<AmsTrayData>& trays,
                           DevAmsType ams_type,
                           const ConnectionSnapshot& connection);
    // Same payload, labelled with the filament system type this agent reports. The
    // connection snapshot is validated again when the queued main-thread
    // transaction commits, so reconnects cannot publish stale data to a newly
    // selected machine.
    void build_ams_payload(int ams_count,
                           int max_lane_index,
                           const std::vector<AmsTrayData>& trays,
                           DevAmsType ams_type,
                           const ConnectionSnapshot& connection,
                           std::string printer_type,
                           std::function<void()> main_thread_commit_hook);

    // Methods that derived classes may need to override or access
    virtual bool init_device_info(const std::string& dev_id, const std::string& dev_ip, const std::string& username, const std::string& password, bool use_ssl, const std::string& port);
    void init_device_model(const std::string& dev_id, const AppConfig* app_config, PresetBundle& preset_bundle);
    // An override must give up its request once `cancelled` returns true, or the destructor waits out its timeout
    virtual bool fetch_device_info(const std::string& base_url,
                                   const std::string& api_key,
                                   MoonrakerDeviceInfo& info,
                                   std::string& error,
                                   const std::function<bool()>& cancelled) const;
    // Starts the print of a file already uploaded to the gcodes root
    virtual bool print_uploaded_file(const PrintParams& params, const std::string& filename);
    // Whether the printer prints a .gcode.3mf bundle as is (its use_3mf option)
    virtual bool accepts_3mf() const;
    void start_status_stream(const std::string& dev_id, const std::string& base_url, const std::string& api_key);
    void stop_status_stream();

    // State access for derived classes
    mutable std::recursive_mutex state_mutex;

    // Helpers
    bool is_numeric(const std::string& value);
    std::string normalize_base_url(bool use_ssl, const std::string& host, const std::string& port);
    std::string sanitize_filename(const std::string& filename);
    std::string join_url(const std::string& base_url, const std::string& path) const;
    bool send_gcode_sync(const std::string& dev_id, const std::string& gcode) const;
    // Posts the request to /printer/print/start
    bool send_jsonrpc_command(const std::string& base_url,
                              const std::string& api_key,
                              const nlohmann::json& request,
                              std::string& response) const;

    // Trim whitespace and convert to uppercase
    static std::string trim_and_upper(const std::string& input);

    // Map filament type to OrcaFilamentLibrary preset ID for AMS sync compatibility
    static std::string map_filament_type_to_generic_id(const std::string& filament_type);

    // Orca: dispatch a message through the registered LAN/cloud message callback
    // (GUI_App::lan_message_arrive_fn -> MachineObject::parse_json("lan", ...)).
    // Exposed to derived classes so K2/Creality telemetry can be pushed into the
    // existing status-parse pipeline from a background reader thread.
    void dispatch_message(const std::string& dev_id, const std::string& payload);

    static void apply_ams_payload(int ams_count,
                                  int max_lane_index,
                                  const std::vector<AmsTrayData>& trays,
                                  DevAmsType ams_type,
                                  const std::vector<std::string>& ams_unit_names,
                                  bool has_free_storage,
                                  const std::string& dev_id,
                                  const std::string& model_id,
                                  const std::string& printer_type,
                                  const std::weak_ptr<ConnectionState>& connection_state,
                                  unsigned long long generation,
                                  const std::function<void()>& main_thread_commit_hook);
    // Callback dispatch helpers are protected so derived agents and regression
    // adapters can exercise the same generation-checked queued transaction.
    void dispatch_local_connect(int state, const std::string& dev_id, const std::string& msg);
    void dispatch_printer_connected(const std::string& dev_id);

private:
    int handle_request(const std::string& dev_id, const std::string& json_str);
    int send_version_info(const std::string& dev_id);
    int send_access_code(const std::string& dev_id);

    // GETs a Moonraker endpoint and parses its JSON answer, giving up once `cancelled` returns true
    bool get_json(const std::string& url,
                  const std::string& api_key,
                  const std::function<bool()>& cancelled,
                  nlohmann::json& json,
                  std::string& error) const;
    bool fetch_object_list(const std::string& base_url,
                           const std::string& api_key,
                           std::set<std::string>& objects,
                           std::string& error) const;
    bool fetch_has_free_storage(const std::string& base_url, const std::string& api_key, bool& has_free, std::string& error) const;
    bool query_printer_status(const std::string& base_url,
                              const std::string& api_key,
                              nlohmann::json& status,
                              std::string& error,
                              const std::function<bool()>& cancelled) const;
    void send_gcode_async(const std::string& dev_id, const std::string& gcode, std::function<void(bool)> on_result = {}) const;

    void announce_printhost_device();
    // Joins a stream stopped from its own callback, so a new stream can start without waiting on it under connect_mutex
    void join_stopped_status_stream();
    void run_status_stream(std::string dev_id, std::string base_url, std::string api_key, StatusStreamTimings timings);
    void handle_ws_message(const std::string& dev_id, const std::string& payload);
    void send_heartbeat_if_due(const std::string& dev_id, std::chrono::milliseconds interval);
    void dispatch_status(const std::string& dev_id);
    // Re-reads whether the gcodes root has free space, and returns whether the answer changed
    bool refresh_storage(const std::string& base_url, const std::string& api_key);
    void update_status_cache(const nlohmann::json& updates);
    nlohmann::json build_print_payload_locked() const;

    // Print control helpers
    int pause_print(const std::string& dev_id);
    int resume_print(const std::string& dev_id);
    int cancel_print(const std::string& dev_id);

    // File upload
    virtual bool upload_gcode(const std::string& local_path,
                      const std::string& filename,
                      const std::string& base_url,
                      const std::string& api_key,
                      OnUpdateStatusFn update_fn,
                      WasCancelledFn cancel_fn);
    // Connection thread management
    void perform_connection_async(const std::string& dev_id,
                                  const std::string& base_url,
                                  const std::string& api_key,
                                  std::shared_ptr<ConnectionState> connection_state,
                                  unsigned long long generation);

    // System-specific filament fetch methods
    bool fetch_hh_filament_info(std::vector<AmsTrayData>& trays, int& max_lane_index);
    bool fetch_moonraker_filament_data(std::vector<AmsTrayData>& trays, int& max_lane_index);
    bool fetch_creality_cfs_data(std::vector<AmsTrayData>& trays, int& max_lane_index);

    static std::string normalize_color_value(const std::string& color);

    std::string ssdp_announced_host;
    std::string ssdp_announced_id;
    std::shared_ptr<ICloudServiceAgent> m_cloud_agent;
    std::string selected_machine;

    OnMsgArrivedFn on_ssdp_msg_fn;
    OnPrinterConnectedFn on_printer_connected_fn;
    GetSubscribeFailureFn on_subscribe_failure_fn;
    OnMessageFn on_message_fn;
    OnMessageFn on_user_message_fn;
    OnLocalConnectedFn on_local_connect_fn;
    OnMessageFn on_local_message_fn;
    QueueOnMainFn queue_on_main_fn;
    OnServerErrFn on_server_err_fn;

    mutable std::recursive_mutex payload_mutex;
    nlohmann::json status_cache;

    std::atomic<int> next_jsonrpc_id{1};
    std::set<std::string> available_objects; // Track for feature detection
    std::atomic<bool> has_storage{false};    // The gcodes root has free space

    std::atomic<bool> ws_stop{false};
    std::atomic<bool> ws_reconnect_requested{false}; // Flag to trigger reconnection
    std::atomic<uint64_t> ws_last_emit_ms{0};
    std::thread ws_thread;
    std::mutex ws_abort_mutex;      // Guards ws_thread and ws_abort
    std::function<void()> ws_abort; // Interrupts whatever the stream thread is waiting on, from any thread

    // Throttling configuration for WebSocket updates
    // Critical changes (state transitions) dispatch immediately; telemetry is throttled
    static constexpr uint64_t STATUS_UPDATE_INTERVAL_MS = 1000; // 1 update/sec for telemetry
    std::atomic<uint64_t> ws_last_dispatch_ms{0};
    std::string last_print_state; // Track state for immediate dispatch on change

    std::shared_ptr<ConnectionState> m_connection_state{std::make_shared<ConnectionState>()};
    std::thread connect_thread;
    mutable std::recursive_mutex connect_mutex;
};

} // namespace Slic3r

#endif
