#pragma once

#include "common/config.hpp"
#include "common/ipc_protocol.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace umr {

enum class DeviceHardwareStatus {
    Offline,
    Unplugged,
    Connected,
    Grabbed,
};

enum class DiffKind {
    Added,
    Modified,
    Removed,
};

struct DiffEntry {
    DiffKind kind{DiffKind::Modified};
    std::string text;
};

struct ConfigDiff {
    std::vector<DiffEntry> entries;
    size_t added{0};
    size_t modified{0};
    size_t removed{0};

    [[nodiscard]] bool empty() const noexcept { return entries.empty(); }
    [[nodiscard]] size_t total() const noexcept { return added + modified + removed; }
};

struct FieldValidation {
    bool valid{false};
    bool empty{true};
    std::string message;
    std::vector<uint16_t> codes;
};

struct MappingDraftValidation {
    FieldValidation from;
    FieldValidation to;
    bool duplicate_trigger{false};
    std::string duplicate_error;

    [[nodiscard]] bool can_save() const noexcept {
        return from.valid && to.valid && !duplicate_trigger;
    }
};

struct DeviceDraftValidation {
    bool valid{false};
    std::string error;
    std::optional<uint16_t> vendor_id;
    std::optional<uint16_t> product_id;
};

struct MappingPreset {
    std::string_view title;
    std::string_view from;
    std::string_view to;
    TriggerMode mode{TriggerMode::Hold};
    std::string_view description;
};

/// Pure, UI-agnostic state, undo/redo history, diffing, and validation model for the TUI.
class TuiModel {
public:
    static constexpr size_t kMaxHistory = 50;

    explicit TuiModel(AppConfig initial = {});

    [[nodiscard]] const AppConfig& config() const noexcept { return config_; }
    [[nodiscard]] const AppConfig& saved_config() const noexcept { return saved_config_; }
    [[nodiscard]] bool is_dirty() const noexcept { return config_ != saved_config_; }

    [[nodiscard]] bool can_undo() const noexcept { return !undo_stack_.empty(); }
    [[nodiscard]] bool can_redo() const noexcept { return !redo_stack_.empty(); }
    [[nodiscard]] size_t undo_depth() const noexcept { return undo_stack_.size(); }
    [[nodiscard]] size_t redo_depth() const noexcept { return redo_stack_.size(); }
    [[nodiscard]] std::string next_undo_label() const;
    [[nodiscard]] std::string next_redo_label() const;

    [[nodiscard]] int& selected_device_ref() noexcept { return selected_device_; }
    [[nodiscard]] int& selected_mapping_ref() noexcept { return selected_mapping_; }
    [[nodiscard]] int selected_device() const noexcept { return selected_device_; }
    [[nodiscard]] int selected_mapping() const noexcept { return selected_mapping_; }

    void set_selected_device(int idx) noexcept;
    void set_selected_mapping(int idx) noexcept;
    void clamp_selections() noexcept;

    [[nodiscard]] const DeviceProfile* current_device() const noexcept;
    [[nodiscard]] const MappingRule* current_mapping() const noexcept;

    std::expected<std::string, std::string> add_device(DeviceProfile profile);
    std::expected<std::string, std::string> update_device(size_t dev_idx, DeviceProfile profile);
    std::expected<std::string, std::string> delete_device(size_t dev_idx);

    std::expected<std::string, std::string> add_mapping(size_t dev_idx, MappingRule rule);
    std::expected<std::string, std::string> update_mapping(size_t dev_idx,
                                                           size_t map_idx,
                                                           MappingRule rule);
    std::expected<std::string, std::string> delete_mapping(size_t dev_idx, size_t map_idx);

    std::expected<std::string, std::string> update_settings(uint32_t grab_timeout_ms,
                                                            bool wayland_only);
    std::expected<std::string, std::string> revert_to_saved();
    void mark_saved();

    std::optional<std::string> undo();
    std::optional<std::string> redo();

    [[nodiscard]] ConfigDiff compute_diff() const;

private:
    struct HistoryEntry {
        AppConfig snapshot;
        std::string label;
        int selected_device{0};
        int selected_mapping{0};
    };

    void push_undo(std::string label);

    AppConfig config_;
    AppConfig saved_config_;
    std::deque<HistoryEntry> undo_stack_;
    std::deque<HistoryEntry> redo_stack_;
    int selected_device_{0};
    int selected_mapping_{0};
};

/// Exact match semantics matching DeviceManager::match_profile.
[[nodiscard]] bool hardware_matches_profile(const ipc::DeviceInfo& hw,
                                            const DeviceProfile& profile);

[[nodiscard]] std::vector<ipc::DeviceInfo> matched_hardware_for(
    const DeviceProfile& profile,
    std::span<const ipc::DeviceInfo> detected);

[[nodiscard]] DeviceHardwareStatus device_hardware_status(
    const DeviceProfile& profile,
    bool daemon_connected,
    std::span<const ipc::DeviceInfo> detected);

[[nodiscard]] std::optional<std::string> profile_covers_device(const AppConfig& cfg,
                                                                 const ipc::DeviceInfo& hw);

[[nodiscard]] std::string format_device_id_pair(const DeviceProfile& profile);
[[nodiscard]] std::string device_display_name(const DeviceProfile& profile);

[[nodiscard]] MappingDraftValidation validate_mapping_draft(
    std::string_view from_text,
    std::string_view to_text,
    const DeviceProfile* dev,
    std::optional<size_t> editing_index = std::nullopt);

[[nodiscard]] DeviceDraftValidation validate_device_draft(std::string_view name,
                                                          std::string_view vid_text,
                                                          std::string_view pid_text);

[[nodiscard]] std::expected<uint32_t, std::string> validate_settings_draft(
    std::string_view grab_timeout_text);

[[nodiscard]] std::span<const MappingPreset> common_mapping_presets();

}  // namespace umr
