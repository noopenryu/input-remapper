#include "tui/tui_model.hpp"

#include "common/key_codes.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <format>
#include <map>
#include <set>
#include <utility>

namespace input_remapper {
namespace {

constexpr size_t kMaxDeviceNameLen = 256;

bool is_valid_text(std::string_view sv) {
    size_t i = 0;
    while (i < sv.size()) {
        unsigned char c = static_cast<unsigned char>(sv[i]);
        if (c < 0x80) {
            if ((c < 0x20 && c != '\t') || c == 0x7f) return false;
            ++i;
            continue;
        }
        size_t len = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
        else return false;
        if (i + len > sv.size()) return false;
        for (size_t k = 1; k < len; ++k) {
            unsigned char cc = static_cast<unsigned char>(sv[i + k]);
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) ||
            (len == 4 && cp < 0x10000) || cp > 0x10FFFF ||
            (cp >= 0xD800 && cp <= 0xDFFF)) {
            return false;
        }
        if (cp >= 0x80 && cp <= 0x9F) return false;
        i += len;
    }
    return true;
}

std::string trim_copy(std::string_view sv) {
    size_t start = 0;
    while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start])) != 0) {
        ++start;
    }
    size_t end = sv.size();
    while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1])) != 0) {
        --end;
    }
    return std::string(sv.substr(start, end - start));
}

std::string to_lower_copy(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char ch : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

bool contains_ci(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return true;
    }
    return to_lower_copy(haystack).find(to_lower_copy(needle)) != std::string::npos;
}

std::expected<std::optional<uint16_t>, std::string> parse_optional_u16(
    std::string_view text,
    std::string_view field_label) {
    std::string trimmed = trim_copy(text);
    if (trimmed.empty()) {
        return std::optional<uint16_t>{std::nullopt};
    }
    if (trimmed.starts_with('-') || trimmed.starts_with('+')) {
        return std::unexpected(std::format("{} cannot have a sign", field_label));
    }
    // Decimal unless 0x-prefixed; never octal (010 is ten) (M6).
    int base = 10;
    std::string_view digits(trimmed);
    if (trimmed.starts_with("0x") || trimmed.starts_with("0X")) {
        base = 16;
        digits.remove_prefix(2);
    }
    if (digits.empty()) {
        return std::unexpected(
            std::format("{} must be 0..65535 or hex like 0x046d", field_label));
    }
    unsigned long val = 0;
    auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), val, base);
    if (ec != std::errc{} || ptr != digits.data() + digits.size() || val > 0xFFFFUL) {
        return std::unexpected(
            std::format("{} must be 0..65535 or hex like 0x046d", field_label));
    }
    return std::optional<uint16_t>{static_cast<uint16_t>(val)};
}

std::vector<uint16_t> canonical_trigger(std::span<const uint16_t> codes) {
    std::vector<uint16_t> out(codes.begin(), codes.end());
    std::ranges::sort(out);
    return out;
}

bool same_device_identity(const DeviceProfile& a, const DeviceProfile& b) {
    return to_lower_copy(trim_copy(a.name)) == to_lower_copy(trim_copy(b.name)) &&
           a.vendor_id == b.vendor_id && a.product_id == b.product_id;
}

std::string format_rule_brief(const MappingRule& rule) {
    std::string base = std::format("{} -> {} [{}]",
                                   format_key_combo(rule.from),
                                   format_key_combo(rule.to),
                                   trigger_mode_to_string(rule.mode));
    if (!rule.description.empty()) {
        base += std::format(" ({})", rule.description);
    }
    return base;
}

std::string format_opt_hex(std::optional<uint16_t> v) {
    if (!v.has_value()) {
        return "any";
    }
    return std::format("0x{:04x}", *v);
}

FieldValidation validate_key_field(std::string_view text, size_t max_keys, std::string_view label) {
    FieldValidation res;
    std::string trimmed = trim_copy(text);
    if (trimmed.empty()) {
        res.empty = true;
        res.valid = false;
        res.message = std::format("Enter or record {} keys", label);
        return res;
    }
    res.empty = false;

    auto parsed = parse_key_combo_string(trimmed);
    if (!parsed) {
        res.valid = false;
        res.message = parsed.error();
        return res;
    }
    if (parsed->size() > max_keys) {
        res.valid = false;
        res.message = std::format("Exceeds max {} keys (got {})", max_keys, parsed->size());
        return res;
    }

    res.valid = true;
    res.codes = std::move(*parsed);
    res.message = format_key_combo(res.codes);
    return res;
}

}  // namespace

TuiModel::TuiModel(AppConfig initial)
    : config_(std::move(initial)), saved_config_(config_) {
    clamp_selections();
}

std::string TuiModel::next_undo_label() const {
    if (undo_stack_.empty()) {
        return {};
    }
    return undo_stack_.back().label;
}

std::string TuiModel::next_redo_label() const {
    if (redo_stack_.empty()) {
        return {};
    }
    return redo_stack_.back().label;
}

void TuiModel::set_selected_device(int idx) noexcept {
    int prev = selected_device_;
    selected_device_ = idx;
    if (selected_device_ != prev) {
        selected_mapping_ = 0;
    }
    clamp_selections();
}

void TuiModel::set_selected_mapping(int idx) noexcept {
    selected_mapping_ = idx;
    clamp_selections();
}

void TuiModel::clamp_selections() noexcept {
    if (config_.devices.empty()) {
        selected_device_ = 0;
        selected_mapping_ = 0;
        return;
    }
    int max_dev = static_cast<int>(config_.devices.size()) - 1;
    selected_device_ = std::clamp(selected_device_, 0, max_dev);

    const auto& mappings = config_.devices[static_cast<size_t>(selected_device_)].mappings;
    if (mappings.empty()) {
        selected_mapping_ = 0;
    } else {
        int max_map = static_cast<int>(mappings.size()) - 1;
        selected_mapping_ = std::clamp(selected_mapping_, 0, max_map);
    }
}

const DeviceProfile* TuiModel::current_device() const noexcept {
    if (selected_device_ < 0 ||
        static_cast<size_t>(selected_device_) >= config_.devices.size()) {
        return nullptr;
    }
    return &config_.devices[static_cast<size_t>(selected_device_)];
}

const MappingRule* TuiModel::current_mapping() const noexcept {
    const DeviceProfile* dev = current_device();
    if (dev == nullptr || selected_mapping_ < 0 ||
        static_cast<size_t>(selected_mapping_) >= dev->mappings.size()) {
        return nullptr;
    }
    return &dev->mappings[static_cast<size_t>(selected_mapping_)];
}

void TuiModel::push_undo(std::string label) {
    undo_stack_.push_back(HistoryEntry{
        .snapshot = config_,
        .label = std::move(label),
        .selected_device = selected_device_,
        .selected_mapping = selected_mapping_,
    });
    while (undo_stack_.size() > kMaxHistory) {
        undo_stack_.pop_front();
    }
    redo_stack_.clear();
}

std::expected<std::string, std::string> TuiModel::add_device(DeviceProfile profile) {
    profile.name = trim_copy(profile.name);
    for (const auto& existing : config_.devices) {
        if (same_device_identity(existing, profile)) {
            return std::unexpected(std::format(
                "Device profile '{}' ({}) already exists", device_display_name(profile),
                format_device_id_pair(profile)));
        }
    }
    AppConfig candidate = config_;
    candidate.devices.push_back(profile);
    if (auto valid = validate_config(candidate); !valid) {
        return std::unexpected(valid.error());
    }

    std::string disp = device_display_name(profile);
    push_undo(std::format("Add device '{}'", disp));
    config_ = std::move(candidate);
    selected_device_ = static_cast<int>(config_.devices.size()) - 1;
    selected_mapping_ = 0;
    clamp_selections();
    return std::format("Added device profile '{}'", disp);
}

std::expected<std::string, std::string> TuiModel::update_device(size_t dev_idx,
                                                                DeviceProfile profile) {
    if (dev_idx >= config_.devices.size()) {
        return std::unexpected("Selected device no longer exists");
    }
    profile.name = trim_copy(profile.name);
    for (size_t i = 0; i < config_.devices.size(); ++i) {
        if (i != dev_idx && same_device_identity(config_.devices[i], profile)) {
            return std::unexpected(std::format(
                "Another device profile '{}' ({}) already exists",
                device_display_name(profile), format_device_id_pair(profile)));
        }
    }
    AppConfig candidate = config_;
    candidate.devices[dev_idx] = profile;
    if (auto valid = validate_config(candidate); !valid) {
        return std::unexpected(valid.error());
    }

    std::string disp = device_display_name(profile);
    push_undo(std::format("Edit device '{}'", disp));
    config_ = std::move(candidate);
    selected_device_ = static_cast<int>(dev_idx);
    clamp_selections();
    return std::format("Updated device '{}'", disp);
}

std::expected<std::string, std::string> TuiModel::delete_device(size_t dev_idx) {
    if (dev_idx >= config_.devices.size()) {
        return std::unexpected("Selected device no longer exists");
    }
    const auto& target = config_.devices[dev_idx];
    std::string disp = device_display_name(target);
    size_t rule_count = target.mappings.size();

    push_undo(std::format("Delete device '{}'", disp));
    config_.devices.erase(config_.devices.begin() + static_cast<std::ptrdiff_t>(dev_idx));
    selected_mapping_ = 0;
    clamp_selections();
    return std::format("Removed '{}' ({} rule{}) — press 'u' to undo",
                       disp, rule_count, rule_count == 1 ? "" : "s");
}

std::expected<std::string, std::string> TuiModel::add_mapping(size_t dev_idx, MappingRule rule) {
    if (dev_idx >= config_.devices.size()) {
        return std::unexpected("Selected device no longer exists");
    }
    AppConfig candidate = config_;
    candidate.devices[dev_idx].mappings.push_back(rule);
    if (auto valid = validate_config(candidate); !valid) {
        return std::unexpected(valid.error());
    }

    std::string from_str = format_key_combo(rule.from);
    push_undo(std::format("Add rule '{}'", from_str));
    config_ = std::move(candidate);
    selected_device_ = static_cast<int>(dev_idx);
    selected_mapping_ = static_cast<int>(config_.devices[dev_idx].mappings.size()) - 1;
    clamp_selections();
    return std::format("Added rule {} -> {}", from_str, format_key_combo(rule.to));
}

std::expected<std::string, std::string> TuiModel::update_mapping(size_t dev_idx,
                                                                 size_t map_idx,
                                                                 MappingRule rule) {
    if (dev_idx >= config_.devices.size() || map_idx >= config_.devices[dev_idx].mappings.size()) {
        return std::unexpected("Selected mapping no longer exists");
    }
    AppConfig candidate = config_;
    candidate.devices[dev_idx].mappings[map_idx] = rule;
    if (auto valid = validate_config(candidate); !valid) {
        return std::unexpected(valid.error());
    }

    std::string from_str = format_key_combo(rule.from);
    push_undo(std::format("Edit rule '{}'", from_str));
    config_ = std::move(candidate);
    selected_device_ = static_cast<int>(dev_idx);
    selected_mapping_ = static_cast<int>(map_idx);
    clamp_selections();
    return std::format("Updated rule {} -> {}", from_str, format_key_combo(rule.to));
}

std::expected<std::string, std::string> TuiModel::delete_mapping(size_t dev_idx, size_t map_idx) {
    if (dev_idx >= config_.devices.size() || map_idx >= config_.devices[dev_idx].mappings.size()) {
        return std::unexpected("Selected mapping no longer exists");
    }
    std::string from_str = format_key_combo(config_.devices[dev_idx].mappings[map_idx].from);
    push_undo(std::format("Delete rule '{}'", from_str));
    auto& mappings = config_.devices[dev_idx].mappings;
    mappings.erase(mappings.begin() + static_cast<std::ptrdiff_t>(map_idx));
    selected_device_ = static_cast<int>(dev_idx);
    clamp_selections();
    return std::format("Removed rule '{}' — press 'u' to undo", from_str);
}

std::expected<std::string, std::string> TuiModel::update_settings(uint32_t grab_timeout_ms,
                                                                  bool wayland_only) {
    if (grab_timeout_ms > 10000) {
        return std::unexpected("Grab timeout must be between 0 and 10000 ms");
    }
    if (config_.grab_timeout_ms == grab_timeout_ms && config_.wayland_only == wayland_only) {
        return std::string("Settings unchanged");
    }
    push_undo("Update settings");
    config_.grab_timeout_ms = grab_timeout_ms;
    config_.wayland_only = wayland_only;
    return std::format("Updated settings (grab_timeout={}ms, wayland_only={})",
                       grab_timeout_ms, wayland_only ? "true" : "false");
}

std::expected<std::string, std::string> TuiModel::revert_to_saved() {
    if (!is_dirty()) {
        return std::string("No unsaved changes to revert");
    }
    push_undo("Revert to saved");
    config_ = saved_config_;
    clamp_selections();
    return std::string("Reverted all unsaved changes — press 'u' to undo");
}

void TuiModel::mark_saved() {
    saved_config_ = config_;
}

std::optional<std::string> TuiModel::undo() {
    if (undo_stack_.empty()) {
        return std::nullopt;
    }
    HistoryEntry entry = std::move(undo_stack_.back());
    undo_stack_.pop_back();

    redo_stack_.push_back(HistoryEntry{
        .snapshot = std::move(config_),
        .label = entry.label,
        .selected_device = selected_device_,
        .selected_mapping = selected_mapping_,
    });
    config_ = std::move(entry.snapshot);
    selected_device_ = entry.selected_device;
    selected_mapping_ = entry.selected_mapping;
    clamp_selections();
    return std::format("Undid: {}", entry.label);
}

std::optional<std::string> TuiModel::redo() {
    if (redo_stack_.empty()) {
        return std::nullopt;
    }
    HistoryEntry entry = std::move(redo_stack_.back());
    redo_stack_.pop_back();

    undo_stack_.push_back(HistoryEntry{
        .snapshot = std::move(config_),
        .label = entry.label,
        .selected_device = selected_device_,
        .selected_mapping = selected_mapping_,
    });
    config_ = std::move(entry.snapshot);
    selected_device_ = entry.selected_device;
    selected_mapping_ = entry.selected_mapping;
    clamp_selections();
    return std::format("Redid: {}", entry.label);
}

ConfigDiff TuiModel::compute_diff() const {
    ConfigDiff diff;
    auto push = [&](DiffKind kind, std::string text) {
        switch (kind) {
            case DiffKind::Added:
                ++diff.added;
                break;
            case DiffKind::Modified:
                ++diff.modified;
                break;
            case DiffKind::Removed:
                ++diff.removed;
                break;
        }
        diff.entries.push_back(DiffEntry{kind, std::move(text)});
    };

    if (saved_config_.grab_timeout_ms != config_.grab_timeout_ms) {
        push(DiffKind::Modified,
             std::format("Settings: grab_timeout_ms {}ms -> {}ms",
                         saved_config_.grab_timeout_ms, config_.grab_timeout_ms));
    }
    if (saved_config_.wayland_only != config_.wayland_only) {
        push(DiffKind::Modified,
             std::format("Settings: wayland_only {} -> {}",
                         saved_config_.wayland_only ? "true" : "false",
                         config_.wayland_only ? "true" : "false"));
    }

    const size_t old_n = saved_config_.devices.size();
    const size_t new_n = config_.devices.size();
    std::vector<bool> old_matched(old_n, false);
    std::vector<bool> new_matched(new_n, false);
    std::vector<std::pair<size_t, size_t>> pairs;

    auto norm_name = [](std::string_view n) { return to_lower_copy(trim_copy(n)); };

    // Pass 1: exact (name, vendor_id, product_id) match, case-insensitive on
    // the name so a case-only rename is a modification, not add+remove (L7).
    for (size_t ni = 0; ni < new_n; ++ni) {
        const auto& nd = config_.devices[ni];
        for (size_t oi = 0; oi < old_n; ++oi) {
            if (old_matched[oi]) {
                continue;
            }
            const auto& od = saved_config_.devices[oi];
            if (norm_name(od.name) == norm_name(nd.name) && od.vendor_id == nd.vendor_id &&
                od.product_id == nd.product_id) {
                old_matched[oi] = true;
                new_matched[ni] = true;
                pairs.emplace_back(oi, ni);
                break;
            }
        }
    }

    // Pass 2: unique name match (handles VID/PID updates). Only pair by name when it
    // occurs exactly once among the still-unmatched profiles on both sides.
    for (size_t ni = 0; ni < new_n; ++ni) {
        if (new_matched[ni] || norm_name(config_.devices[ni].name).empty()) {
            continue;
        }
        const std::string name_norm = norm_name(config_.devices[ni].name);
        size_t new_count = 0;
        for (size_t nj = 0; nj < new_n; ++nj) {
            if (!new_matched[nj] && norm_name(config_.devices[nj].name) == name_norm) {
                ++new_count;
            }
        }
        if (new_count != 1) {
            continue;
        }
        size_t old_count = 0;
        size_t found_oi = old_n;
        for (size_t oi = 0; oi < old_n; ++oi) {
            if (!old_matched[oi] && norm_name(saved_config_.devices[oi].name) == name_norm) {
                ++old_count;
                found_oi = oi;
            }
        }
        if (old_count == 1) {
            old_matched[found_oi] = true;
            new_matched[ni] = true;
            pairs.emplace_back(found_oi, ni);
        }
    }

    // Pass 3: same-index positional match if counts match (handles profile
    // renames cleanly) — but only when the pair plausibly is the same
    // profile (same IDs or a shared trigger), so a delete+add replacement
    // is not misclassified as a rename (L7).
    if (old_n == new_n) {
        for (size_t i = 0; i < old_n; ++i) {
            if (old_matched[i] || new_matched[i]) {
                continue;
            }
            const auto& od = saved_config_.devices[i];
            const auto& nd = config_.devices[i];
            bool same_ids = od.vendor_id == nd.vendor_id && od.product_id == nd.product_id;
            bool shared_trigger = false;
            for (const auto& nr : nd.mappings) {
                for (const auto& orule : od.mappings) {
                    if (canonical_trigger(nr.from) == canonical_trigger(orule.from)) {
                        shared_trigger = true;
                    }
                }
            }
            if (same_ids || shared_trigger) {
                old_matched[i] = true;
                new_matched[i] = true;
                pairs.emplace_back(i, i);
            }
        }
    }

    for (const auto& [oi, ni] : pairs) {
        const auto& od = saved_config_.devices[oi];
        const auto& nd = config_.devices[ni];
        std::string dev_label = device_display_name(nd);

        if (od.name != nd.name) {
            push(DiffKind::Modified,
                 std::format("[{}] Renamed: '{}' -> '{}'",
                             dev_label, device_display_name(od), dev_label));
        }
        if (od.enabled != nd.enabled) {
            push(DiffKind::Modified,
                 std::format("[{}] {}", dev_label, nd.enabled ? "Enabled" : "Disabled"));
        }
        if (od.vendor_id != nd.vendor_id || od.product_id != nd.product_id) {
            push(DiffKind::Modified,
                 std::format("[{}] IDs: {}:{} -> {}:{}",
                             dev_label,
                             format_opt_hex(od.vendor_id), format_opt_hex(od.product_id),
                             format_opt_hex(nd.vendor_id), format_opt_hex(nd.product_id)));
        }

        std::map<std::vector<uint16_t>, const MappingRule*> old_rules;
        for (const auto& r : od.mappings) {
            old_rules.emplace(canonical_trigger(r.from), &r);
        }
        std::set<std::vector<uint16_t>> seen_triggers;

        for (const auto& nr : nd.mappings) {
            auto key = canonical_trigger(nr.from);
            seen_triggers.insert(key);
            auto it = old_rules.find(key);
            // Compare with trigger order canonicalized (matching is by sorted
            // trigger) and description trimmed, so a pure reorder or
            // whitespace-only description edit is not a spurious "modified" (L7).
            auto rules_equivalent = [](const MappingRule& a, const MappingRule& b) {
                return canonical_trigger(a.from) == canonical_trigger(b.from) && a.to == b.to &&
                       a.mode == b.mode && trim_copy(a.description) == trim_copy(b.description);
            };
            if (it == old_rules.end()) {
                push(DiffKind::Added, std::format("[{}] {}", dev_label, format_rule_brief(nr)));
            } else if (!rules_equivalent(*it->second, nr)) {
                push(DiffKind::Modified,
                     std::format("[{}] {} (was -> {} [{}])",
                                 dev_label,
                                 format_rule_brief(nr),
                                 format_key_combo(it->second->to),
                                 trigger_mode_to_string(it->second->mode)));
            }
        }
        for (const auto& orule : od.mappings) {
            auto key = canonical_trigger(orule.from);
            if (!seen_triggers.contains(key)) {
                push(DiffKind::Removed,
                     std::format("[{}] {}", dev_label, format_rule_brief(orule)));
            }
        }
    }

    for (size_t oi = 0; oi < old_n; ++oi) {
        if (old_matched[oi]) {
            continue;
        }
        const auto& od = saved_config_.devices[oi];
        push(DiffKind::Removed,
             std::format("Device '{}' ({} rule{})",
                         device_display_name(od),
                         od.mappings.size(),
                         od.mappings.size() == 1 ? "" : "s"));
    }

    for (size_t ni = 0; ni < new_n; ++ni) {
        if (new_matched[ni]) {
            continue;
        }
        const auto& nd = config_.devices[ni];
        push(DiffKind::Added,
             std::format("Device '{}' ({} rule{})",
                         device_display_name(nd),
                         nd.mappings.size(),
                         nd.mappings.size() == 1 ? "" : "s"));
    }

    return diff;
}

bool hardware_matches_profile(const ipc::DeviceInfo& hw, const DeviceProfile& profile) {
    if (profile.vendor_id.has_value() && *profile.vendor_id != hw.vendor_id) {
        return false;
    }
    if (profile.product_id.has_value() && *profile.product_id != hw.product_id) {
        return false;
    }
    if (!profile.name.empty() && !contains_ci(hw.name, profile.name)) {
        return false;
    }
    return true;
}

std::vector<ipc::DeviceInfo> matched_hardware_for(
    const DeviceProfile& profile,
    std::span<const ipc::DeviceInfo> detected) {
    std::vector<ipc::DeviceInfo> out;
    for (const auto& hw : detected) {
        if (hardware_matches_profile(hw, profile)) {
            out.push_back(hw);
        }
    }
    return out;
}

DeviceHardwareStatus device_hardware_status(
    const DeviceProfile& profile,
    bool daemon_connected,
    std::span<const ipc::DeviceInfo> detected) {
    if (!daemon_connected) {
        return DeviceHardwareStatus::Offline;
    }
    bool any_connected = false;
    for (const auto& hw : detected) {
        if (!hardware_matches_profile(hw, profile)) {
            continue;
        }
        if (hw.grabbed) {
            return DeviceHardwareStatus::Grabbed;
        }
        any_connected = true;
    }
    return any_connected ? DeviceHardwareStatus::Connected : DeviceHardwareStatus::Unplugged;
}

std::optional<std::string> profile_covers_device(const AppConfig& cfg,
                                                 const ipc::DeviceInfo& hw) {
    for (const auto& prof : cfg.devices) {
        if (hardware_matches_profile(hw, prof)) {
            return device_display_name(prof);
        }
    }
    return std::nullopt;
}

std::string format_device_id_pair(const DeviceProfile& profile) {
    return std::format("{}:{}",
                       format_opt_hex(profile.vendor_id),
                       format_opt_hex(profile.product_id));
}

std::string device_display_name(const DeviceProfile& profile) {
    if (!profile.name.empty()) {
        return profile.name;
    }
    return format_device_id_pair(profile);
}

MappingDraftValidation validate_mapping_draft(std::string_view from_text,
                                              std::string_view to_text,
                                              const DeviceProfile* dev,
                                              std::optional<size_t> editing_index) {
    MappingDraftValidation out;
    out.from = validate_key_field(from_text, 6, "trigger");
    out.to = validate_key_field(to_text, 8, "output");

    if (out.from.valid && dev != nullptr) {
        auto target_trig = canonical_trigger(out.from.codes);
        for (size_t i = 0; i < dev->mappings.size(); ++i) {
            if (editing_index.has_value() && *editing_index == i) {
                continue;
            }
            if (canonical_trigger(dev->mappings[i].from) == target_trig) {
                out.duplicate_trigger = true;
                const auto& conflict = dev->mappings[i];
                if (conflict.description.empty()) {
                    out.duplicate_error = std::format(
                        "Trigger already mapped in rule #{} (-> {})",
                        i + 1, format_key_combo(conflict.to));
                } else {
                    out.duplicate_error = std::format(
                        "Trigger already mapped in rule #{} ({})",
                        i + 1, conflict.description);
                }
                break;
            }
        }
    }
    return out;
}

DeviceDraftValidation validate_device_draft(std::string_view name,
                                            std::string_view vid_text,
                                            std::string_view pid_text) {
    DeviceDraftValidation out;
    std::string trimmed_name = trim_copy(name);

    auto vid = parse_optional_u16(vid_text, "Vendor ID");
    if (!vid) {
        out.error = vid.error();
        return out;
    }
    auto pid = parse_optional_u16(pid_text, "Product ID");
    if (!pid) {
        out.error = pid.error();
        return out;
    }

    if (trimmed_name.size() > kMaxDeviceNameLen) {
        out.error = std::format("Device name exceeds max {} characters", kMaxDeviceNameLen);
        return out;
    }
    if (!is_valid_text(trimmed_name)) {
        out.error = "Device name contains invalid UTF-8 or control characters";
        return out;
    }
    if (trimmed_name.empty() && !(vid->has_value() && pid->has_value())) {
        out.error = "Provide a device name substring, or both Vendor ID and Product ID";
        return out;
    }

    out.valid = true;
    out.name = trimmed_name;
    out.vendor_id = *vid;
    out.product_id = *pid;
    return out;
}

std::expected<uint32_t, std::string> validate_settings_draft(std::string_view grab_timeout_text) {
    std::string trimmed = trim_copy(grab_timeout_text);
    if (trimmed.empty()) {
        return std::unexpected("Grab timeout cannot be empty (0..10000 ms)");
    }
    if (trimmed.starts_with('-') || trimmed.starts_with('+')) {
        return std::unexpected("Grab timeout must be a non-negative integer");
    }
    try {
        size_t idx = 0;
        unsigned long val = std::stoul(trimmed, &idx, 10);
        if (idx != trimmed.size() || val > 10000UL) {
            return std::unexpected("Grab timeout must be between 0 and 10000 ms");
        }
        return static_cast<uint32_t>(val);
    } catch (const std::exception&) {
        return std::unexpected("Grab timeout must be an integer (0..10000 ms)");
    }
}

std::span<const MappingPreset> common_mapping_presets() {
    static constexpr std::array<MappingPreset, 10> kPresets{{
        {"Browser Back (Side Btn)", "BTN_SIDE", "KEY_LEFTALT + KEY_LEFT", TriggerMode::Tap,
         "Browser Back"},
        {"Browser Forward (Extra Btn)", "BTN_EXTRA", "KEY_LEFTALT + KEY_RIGHT", TriggerMode::Tap,
         "Browser Forward"},
        {"Copy (Side Btn)", "BTN_SIDE", "KEY_LEFTCTRL + KEY_C", TriggerMode::Tap, "Copy"},
        {"Paste (Extra Btn)", "BTN_EXTRA", "KEY_LEFTCTRL + KEY_V", TriggerMode::Tap, "Paste"},
        {"GNOME Activities Overview", "BTN_MIDDLE", "KEY_LEFTMETA", TriggerMode::Hold,
         "GNOME Activities Overview"},
        {"CapsLock to Escape", "KEY_CAPSLOCK", "KEY_ESC", TriggerMode::Hold,
         "CapsLock to Escape"},
        {"Close Tab (Middle Btn)", "BTN_MIDDLE", "KEY_LEFTCTRL + KEY_W", TriggerMode::Tap,
         "Close Tab"},
        {"New Terminal Tab (F13)", "KEY_F13", "KEY_LEFTCTRL + KEY_LEFTSHIFT + KEY_T",
         TriggerMode::Tap, "New Terminal Tab"},
        {"Switch Window (Side Btn)", "BTN_SIDE", "KEY_LEFTALT + KEY_TAB", TriggerMode::Tap,
         "Switch Window"},
        {"Mute Audio (Middle Btn)", "BTN_MIDDLE", "KEY_MUTE", TriggerMode::Tap, "Mute Audio"},
    }};
    return kPresets;
}

}  // namespace input_remapper
