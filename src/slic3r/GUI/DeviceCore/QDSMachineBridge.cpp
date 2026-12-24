#include "QDSMachineBridge.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <vector>

#include <wx/app.h>
#include <wx/evtloop.h>
#include <wx/thread.h>

#include "DevBed.h"
#include "DevChamber.h"
//lp02
#include "DevFan.h"
#include "DevConfig.h"
#include "DevPrintOptions.h"
#include "DevLamp.h"
#include "DevExtruderSystem.h"
#include "DevFilaSystem.h"
#include "DevInfo.h"
#include "DevManager.h"
#include "DevNozzleSystem.h"
#include "libslic3r/Log.hpp"


#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/QDSDeviceManager.hpp"
//lp02
#include "slic3r/GUI/Plater.hpp"

namespace Slic3r {
namespace {

struct QDSTraySnapshot
{
    bool        exists{ false };
    std::string filament_id;
    std::string type;
    std::string name;
    std::string color;
    int         min_temp{ 0 };
    int         max_temp{ 0 };
    int         box_min_temp{ 0 };
    int         box_max_temp{ 0 };
    int         remain{ -1 }; // 0~100，-1 表示设备未上报
};

struct QDSBoxSnapshot
{
    int  temperature{ 0 };
    int  humidity{ 0 };
    int  dry_state{ 0 };
    long end_time{ 0 };
    int  target_temp{ 0 };
    bool online{ false };

    std::array<QDSTraySnapshot, 4> trays;
};

struct QDSStatusSnapshot
{
    std::string dev_name;
    std::string dev_ip;
    std::string printer_type;
    std::string firmware_version;

    bool        online{ false };
    std::string link_state;
    std::string print_status;

    //lp02
    std::string thumbnail_url;
    std::string print_stage;
    std::string print_total_time;
    std::string filament_weight;
    int  remaining_time{ 0 };
    int  speed_percent{100};
    int  progress{ 0 };
    int  cur_layer{ 0 };
    int  total_layer{ 0 };
    int  plate_index{ 1 };
    bool case_light{ false };
    //lp02
    bool extruder_has_filament{false};
    std::uint32_t fan_gear{0};
    float chamber_fan_speed{ 0.f };

    //y87
    std::array<int, 4> box_error_status{};
    std::array<int, 4> box_flow_state{};

    float bed_temp{ 0.f }, bed_target{ 0.f };
    float nozzle_temp{ 0.f }, nozzle_target{ 0.f };
    float chamber_temp{ 0.f }, chamber_target{ 0.f };
    float nozzle_diameter{ 0.f };

    std::vector<int> nozzle_temp_range;
    std::vector<int> bed_temp_range;

    std::string gcode_file;
    std::string cur_slot;

    int  box_count{ 0 };
    std::array<QDSBoxSnapshot, 4> boxes;
    QDSTraySnapshot               external;
    bool                          auto_read_rfid{ false };
    bool                          init_detect{ false };
    bool                          auto_reload_detect{ false };
    //lp02
    long long                     tray_reading_bits{ 0 };
    std::string                   box_signature;
    bool                          is_net_device{ false };
    bool                          is_local_transitioned {false};
    bool                          enable_polar_cooler {false};
};

float to_float(const std::string& s)
{
    if (s.empty()) { return 0.f; }
    char*       end = nullptr;
    const float v   = std::strtof(s.c_str(), &end);
    return (end && end != s.c_str()) ? v : 0.f;
}

std::string normalize_print_status(const std::string& qds_state)
{
    if (qds_state.empty()) { return "IDLE"; }
    if (qds_state == "cancelled" || qds_state == "canceled") { return "IDLE"; }
    //lp02
    //if (qds_state == "standy") { return "standby"; }
    if (qds_state == "standby" || qds_state == "standy") { return "IDLE"; }
    if (qds_state == "paused") { return "PAUSE"; }
    if (qds_state == "printing") { return "RUNNING"; }
    if (qds_state == "complete") { return "FINISH"; }
    if (qds_state == "error") { return "FAILED"; }
    return qds_state;
}

constexpr int kQdsSlotsPerBox = 4;
constexpr int kQdsMaxBoxes    = 4;
constexpr int kQdsExtSlotIdx  = 16;

int parse_cur_slot_index(const std::string& cur_slot)
{
    std::string digits;
    int         runs     = 0;
    bool        in_digit = false;

    for (const char ch : cur_slot) {
        const bool is_digit = ch >= '0' && ch <= '9';
        if (is_digit) {
            if (!in_digit) {
                ++runs;
                digits.clear();
            }
            digits += ch;
        }
        in_digit = is_digit;
    }

    if (runs != 1 || digits.empty()) { return -1; }

    const int index = std::atoi(digits.c_str());
    if (index < 0 || index > kQdsExtSlotIdx) { return -1; }
    return index;
}

std::string normalize_tray_color(const std::string& color)
{
    std::string v = color;
    if (!v.empty() && v[0] == '#') { v.erase(0, 1); }
    if (v.size() == 6) { v += "FF"; }
    return v;
}

std::string to_hex_bits(unsigned long long value)
{
    static const char* kHex = "0123456789ABCDEF";
    std::string        out(8, '0');
    for (int i = 7; i >= 0 && value != 0; --i, value >>= 4) { out[i] = kHex[value & 0xF]; }
    return out;
}

int qds_humidity_percent_to_level(int percent)
{
    if(percent <= 0)
        return 1;
    if(percent >=100 )
        return 5;
    switch(percent / 20) {
        case 0: return 1;
        case 1: return 2;
        case 2: return 3;
        case 3: return 4;
        default: return 5;
    }
}

void take_tray_snapshot(const GUI::QDSDevice::Filament& f, QDSTraySnapshot& out)
{
    out.exists      = f.hasMaterial;
    out.filament_id = f.filament_id;
    out.type        = f.type;
    out.name        = f.name;
    out.color       = normalize_tray_color(f.colorHexCode);
    out.min_temp    = f.minTemp;
    out.max_temp    = f.maxTemp;
    out.box_min_temp = f.boxMinTemp;
    out.box_max_temp = f.boxMaxTemp;
    out.remain       = f.remainPercent;
}

void append_tray_signature(std::string& sig, const QDSTraySnapshot& t)
{
    sig += (t.exists ? '1' : '0');
    sig += ':';
    sig += t.filament_id;
    sig += ':';
    sig += t.type;
    sig += ':';
    sig += t.name;
    sig += ':';
    sig += t.color;
    sig += ':';
    sig += std::to_string(t.min_temp);
    sig += ':';
    sig += std::to_string(t.max_temp);
    sig += ':';
    sig += std::to_string(t.remain);
    sig += ';';
}

std::string build_box_signature(const QDSStatusSnapshot& s)
{
    std::string sig;
    sig.reserve(1024);
    sig += std::to_string(s.box_count);
    sig += '|';
    sig += (s.auto_read_rfid ? '1' : '0');
    sig += (s.init_detect ? '1' : '0');
    sig += (s.auto_reload_detect ? '1' : '0');
    sig += '|';
    for (const QDSBoxSnapshot& box : s.boxes) {
        sig += std::to_string(box.temperature);
        sig += ',';
        sig += std::to_string(box.humidity);
        sig += ',';
        sig += std::to_string(box.dry_state);
        sig += ',';
        //lp02
        //sig += std::to_string(box.end_time / 60);
        sig += std::to_string(box.end_time);
        sig += ',';
        sig += std::to_string(box.target_temp);
        sig += ',';
        sig += (box.online ? '1' : '0');
        sig += ':';
        for (const QDSTraySnapshot& tray : box.trays) { append_tray_signature(sig, tray); }
    }
    sig += "ext:";
    append_tray_signature(sig, s.external);
    sig += "|cur:";
    sig += s.cur_slot;
    return sig;
}

QDSStatusSnapshot take_snapshot(const GUI::QDSDevice& dev)
{
    QDSStatusSnapshot s;
    s.dev_name     = dev.m_name;
    s.dev_ip       = dev.m_ip;
    s.printer_type = dev.m_model_id.empty() ? dev.m_type : dev.m_model_id;
    s.firmware_version = dev.m_firmware_version;

    s.link_state   = normalize_print_status(dev.m_status);
    s.online       = dev.m_status != "offline" && dev.m_status != "Unauthorized";
    s.print_status = normalize_print_status(dev.m_status);

    int percent = static_cast<int>(std::lround(dev.m_print_progress_float * 100.0));
    if (percent < 0) { percent = 0; }
    if (percent > 100) { percent = 100; }
    s.progress = percent;

    s.cur_layer   = dev.m_print_cur_layer;
    s.total_layer = dev.m_print_total_layer;
    s.plate_index = dev.m_plate_index;
    s.case_light  = dev.m_case_light;
    //lp02
    const auto fan_byte = [](float speed) -> std::uint32_t {
        return static_cast<std::uint32_t>(std::lround(std::clamp(speed, 0.0f, 1.0f) * 255.0f));
    };
    s.fan_gear = fan_byte(dev.m_cooling_fan_speed) | (fan_byte(dev.m_auxiliary_fan_speed) << 8) | (fan_byte(dev.m_chamber_circulation_fan_speed) << 16);
    s.chamber_fan_speed = dev.m_chamber_fan_speed;
    s.extruder_has_filament = dev.m_extruder_filament;
    for (int i = 0; i < kQdsMaxBoxes; ++i) {
        if (i < static_cast<int>(dev.m_box_error_status.size()))
            s.box_error_status[i] = dev.m_box_error_status[i];
        if (i < static_cast<int>(dev.m_box_flow_state.size()))
            s.box_flow_state[i] = dev.m_box_flow_state[i];
    }
    s.gcode_file  = dev.m_print_filename;

    s.bed_temp       = to_float(dev.m_bed_temperature);
    s.bed_target     = to_float(dev.m_target_bed);
    s.nozzle_temp    = to_float(dev.m_extruder_temperature);
    s.nozzle_target  = to_float(dev.m_target_extruder);
    s.chamber_temp   = to_float(dev.m_chamber_temperature);
    s.chamber_target = to_float(dev.m_target_chamber);
    s.nozzle_diameter = dev.m_nozzle_diameter.load();
    s.enable_polar_cooler = dev.m_enable_polar_cooler.load();

    const int nozzle_temp_min = dev.m_nozzle_temp_min.load();
    const int nozzle_temp_max = dev.m_nozzle_temp_max.load();
    if (nozzle_temp_min >= 0 && nozzle_temp_max >= nozzle_temp_min) {
        s.nozzle_temp_range = { nozzle_temp_min, nozzle_temp_max };
    }
    const int bed_temp_min = dev.m_bed_temp_min.load();
    const int bed_temp_max = dev.m_bed_temp_max.load();
    if (bed_temp_min >= 0 && bed_temp_max >= bed_temp_min) {
        s.bed_temp_range = { bed_temp_min, bed_temp_max };
    }

    s.box_count = dev.m_box_count;
    if (s.box_count < 0) { s.box_count = 0; }
    if (s.box_count > kQdsMaxBoxes) { s.box_count = kQdsMaxBoxes; }
    s.cur_slot = dev.m_cur_slot;

    s.auto_read_rfid     = dev.m_auto_read_rfid;
    s.init_detect        = dev.m_init_detect;
    s.auto_reload_detect = dev.m_auto_reload_detect;
    s.is_net_device      = dev.is_net_device;
    s.is_local_transitioned = dev.is_local_transitioned;

    for (int i = 0; i < kQdsMaxBoxes; ++i) {
        if (i < static_cast<int>(dev.m_boxTemperature.size())) { s.boxes[i].temperature = dev.m_boxTemperature[i]; }
        if (i < static_cast<int>(dev.m_boxHumidity.size())) { s.boxes[i].humidity = dev.m_boxHumidity[i]; }
        if (i < static_cast<int>(dev.m_boxDryState.size())) { s.boxes[i].dry_state = dev.m_boxDryState[i]; }
        if (i < static_cast<int>(dev.m_boxEndTime.size())) { s.boxes[i].end_time = dev.m_boxEndTime[i]; }
        if (i < static_cast<int>(dev.m_boxDryTargetTemp.size())) { s.boxes[i].target_temp = dev.m_boxDryTargetTemp[i]; }
        if (i < static_cast<int>(dev.m_boxOnline.size())) { s.boxes[i].online = dev.m_boxOnline[i] != 0; }

        for (int slot = 0; slot < kQdsSlotsPerBox; ++slot) {
            const int idx = i * kQdsSlotsPerBox + slot;
            if (idx < static_cast<int>(dev.m_boxData.size())) {
                take_tray_snapshot(dev.m_boxData[idx], s.boxes[i].trays[slot]);
                //lp02
                if (dev.m_boxData[idx].hasMaterial && dev.m_boxData[idx].read_rfid_state == 1)
                    s.tray_reading_bits |= (1LL << idx);
            }
        }
    }
    if (kQdsExtSlotIdx < static_cast<int>(dev.m_boxData.size())) {
        take_tray_snapshot(dev.m_boxData[kQdsExtSlotIdx], s.external);
    }
    
    //lp02
    s.speed_percent     = dev.m_print_speed_display_percent;
    s.thumbnail_url     = dev.m_print_png_url;
    s.print_stage       = dev.m_print_msg;
    s.print_total_time  = dev.m_print_total_time;
    s.filament_weight   = dev.m_filament_weight;
    if (s.print_status == "RUNNING" || s.print_status == "PAUSE") {
        int total_seconds = 0;
        {
            std::lock_guard<std::mutex> lock(dev.m_file_info_mtx);
            for (const auto& file : dev.file_info) {
                if (file.file_name != dev.m_print_filename)
                    continue;
                if (dev.m_plate_index > 0 &&
                    static_cast<size_t>(dev.m_plate_index) <= file.plates.size()) {
                    total_seconds = std::atoi(file.plates[dev.m_plate_index - 1].print_time_seconds.c_str());
                }
                break;
            }
        }
        const float progress = dev.m_print_progress_float;
        const int duration = std::atoi(dev.m_print_duration.c_str());
        //lp02
        if (progress < 0.5f && total_seconds > 0) {
            s.remaining_time = std::max(0, total_seconds - duration);
        } else if (progress > 0 && progress < 1 && duration > 0) {
            s.remaining_time = static_cast<int>(duration / static_cast<double>(progress)) - duration;
        }
    }

    s.box_signature = build_box_signature(s);
    return s;
}

// Derive MachineObject::ams_status_main from per-box error/flow state.
// Any box error takes precedence; otherwise the first active flow state wins
// in priority order: 1 feeding > 2 retracting > 3 RFID reading.
// Drying is not derived here; it is carried by m_boxDryState -> s.boxes[i].dry_state.
AmsStatusMain derive_ams_status_main(const QDSStatusSnapshot& s)
{
    for (int box = 0; box < kQdsMaxBoxes; ++box) {
        if (s.box_error_status[box] != 0) { return AMS_STATUS_MAIN_UNKNOWN; }
    }
    static constexpr int kFlowPriority[] = { 1, 2, 3 };
    static constexpr AmsStatusMain kFlowStatus[] = {
        AMS_STATUS_MAIN_FILAMENT_CHANGE,
        AMS_STATUS_MAIN_COLD_PULL,
        AMS_STATUS_MAIN_RFID_IDENTIFYING
    };
    for (int p = 0; p < 3; ++p) {
        for (int box = 0; box < kQdsMaxBoxes; ++box) {
            if (s.box_flow_state[box] == kFlowPriority[p]) { return kFlowStatus[p]; }
        }
    }
    return AMS_STATUS_MAIN_IDLE;
}

void apply_ams_snapshot(MachineObject* obj, const QDSStatusSnapshot& s)
{
    if (!obj) { return; }
    std::shared_ptr<DevFilaSystem> fila_system = obj->GetFilaSystem();
    if (!fila_system) { return; }

    DevAmsSystemSetting& ams_setting = fila_system->GetAmsSystemSetting();
    ams_setting.SetDetectOnInsertEnabled(s.auto_read_rfid);   // 插入时自动读 RFID
    ams_setting.SetDetectOnPowerupEnabled(s.init_detect);     // 开机检测
    ams_setting.SetAutoRefillEnabled(s.auto_reload_detect);   // 自动续料
    //lp02
    obj->is_support_filament_backup = s.box_count > 0;
    obj->tray_reading_bits = s.tray_reading_bits;
    obj->ams_status_main = derive_ams_status_main(s);

    if (obj->qds_box_signature == s.box_signature) { return; }
    obj->qds_box_signature = s.box_signature;

    unsigned long long ams_bits  = 0;
    unsigned long long tray_bits = 0;
    //lp02
    std::map<std::pair<std::string, std::string>, int> colorGroups;
    for (int box = 0; box < s.box_count; ++box) {
        ams_bits |= (1ULL << box);
        for (int slot = 0; slot < kQdsSlotsPerBox; ++slot) {
            if (s.boxes[box].trays[slot].exists) { tray_bits |= (1ULL << (box * kQdsSlotsPerBox + slot)); }
            //lp02
            const auto& t = s.boxes[box].trays[slot];
            if (t.exists && !t.name.empty() && !t.color.empty())
                colorGroups[{t.name, t.color}] |= 1 << (box * kQdsSlotsPerBox + slot);
        }
    }
    const std::string tray_bits_str = to_hex_bits(tray_bits);

    json  j;
    //lp02
    j["filam_bak"] = json::array();
    for (const auto& [key, mask] : colorGroups) {
        if (mask & (mask - 1))
            j["filam_bak"].push_back(mask);
    }
    json& j_ams = j["ams"];
    j_ams["ams_exist_bits"]      = to_hex_bits(ams_bits);
    j_ams["tray_exist_bits"]     = tray_bits_str;
    j_ams["tray_read_done_bits"] = tray_bits_str;
    j_ams["version"]             = 1;

    const int cur_slot_index = parse_cur_slot_index(s.cur_slot);
    if (cur_slot_index >= 0) {
        j_ams["tray_now"] = std::to_string(cur_slot_index >= kQdsExtSlotIdx ? VIRTUAL_TRAY_DEPUTY_ID : cur_slot_index);
    }

    const long long now_s = std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count();

    json ams_array = json::array();
    for (int box = 0; box < s.box_count; ++box) {
        const QDSBoxSnapshot& src = s.boxes[box];

        const int qds_dry_status = src.dry_state != 0 ? static_cast<int>(DevAms::DryStatus::Drying)
                                                      : static_cast<int>(DevAms::DryStatus::Off);                                      
        //lp02
        // const unsigned long long info = (static_cast<unsigned long long>(DevAmsType::N3F) & 0xFU) |
        //                                 ((static_cast<unsigned long long>(qds_dry_status) & 0xFU) << 4);
        const int qds_dry_sub_status = src.dry_state != 0 ? static_cast<int>(DevAms::DrySubStatus::Heating)
                                                        : static_cast<int>(DevAms::DrySubStatus::Off);
        const unsigned long long info = (static_cast<unsigned long long>(DevAmsType::N3F) & 0xFU) |
                                        ((static_cast<unsigned long long>(qds_dry_status) & 0xFU) << 4) |
                                        ((static_cast<unsigned long long>(qds_dry_sub_status) & 0x3U) << 22);

        json j_box;
        j_box["id"]           = std::to_string(box);
        j_box["info"]         = to_hex_bits(info);
        j_box["temp"]         = std::to_string(src.temperature);
        j_box["humidity_raw"] = std::to_string(src.humidity);
        const int humidity_level = qds_humidity_percent_to_level(src.humidity);
        if (humidity_level > 0) { j_box["humidity"] = std::to_string(humidity_level); }
        //lp02
        //if (src.end_time > now_s) { j_box["dry_time"] = static_cast<int>((src.end_time - now_s) / 60); }
        j_box["dry_time"] = src.dry_state != 0 ? static_cast<int>(src.end_time) : 0;

        if (src.target_temp > 0) {
            json j_dry_setting;
            j_dry_setting["dry_temperature"] = src.target_temp;
            for (int slot = 0; slot < kQdsSlotsPerBox; ++slot) {
                if (src.trays[slot].exists && !src.trays[slot].filament_id.empty()) {
                    j_dry_setting["dry_filament"] = src.trays[slot].filament_id;
                    break;
                }
            }
            //lp02
            // if (src.dry_state != 0 && src.end_time > now_s) {
            //     const int remain_min = static_cast<int>((src.end_time - now_s) / 60);
            //     j_dry_setting["dry_duration"] = remain_min > 0 ? (remain_min + 59) / 60 : 1;
            // }
            if (src.dry_state != 0 && src.end_time > 0) {
                j_dry_setting["dry_duration"] = static_cast<int>((src.end_time + 59) / 60);
            }
            j_box["dry_setting"] = std::move(j_dry_setting);
        }

        json tray_array = json::array();
        for (int slot = 0; slot < kQdsSlotsPerBox; ++slot) {
            const QDSTraySnapshot& t = src.trays[slot];

            json j_tray;
            j_tray["id"] = std::to_string(slot);
            if (t.exists) {
                j_tray["tray_info_idx"]   = t.filament_id;
                j_tray["tray_type"]       = t.type;
                j_tray["tray_sub_brands"] = t.name;
                j_tray["nozzle_temp_min"] = std::to_string(t.min_temp);
                j_tray["nozzle_temp_max"] = std::to_string(t.max_temp);
                if (!t.color.empty()) {
                    j_tray["tray_color"] = t.color;
                    //lp02
                    j_tray["cols"] = json::array({t.color});
                }
                if (t.remain >= 0) { j_tray["remain"] = t.remain; }
            }
            tray_array.push_back(std::move(j_tray));
        }
        j_box["tray"] = std::move(tray_array);
        ams_array.push_back(std::move(j_box));
    }
    j_ams["ams"] = std::move(ams_array);

    DevFilaSystemParser::ParseV1_0(j, obj, fila_system.get(), /*key_field_only=*/false);

    if (DevExtderSystem* extder_system = obj->GetExtderSystem()) {
        ExtderSystemParser::ParseV1_0(j, extder_system);
    }

    const QDSTraySnapshot& ext = s.external;
    if (ext.exists) {
        json j_tray;
        j_tray["tray_info_idx"]   = ext.filament_id;
        j_tray["tray_type"]       = ext.type;
        j_tray["tray_sub_brands"] = ext.name;
        if (ext.min_temp > 0) { j_tray["nozzle_temp_min"] = std::to_string(ext.min_temp); }
        if (ext.max_temp > 0) { j_tray["nozzle_temp_max"] = std::to_string(ext.max_temp); }
        if (!ext.color.empty()) { j_tray["tray_color"] = ext.color; }

        json j_vt;
        j_vt["vt_tray"] = std::move(j_tray);
        fila_system->ParseVirtualTrayInfos(j_vt);

        if (!ext.type.empty() || !ext.name.empty() || !ext.filament_id.empty() || !ext.color.empty()) {
            DevAmsTray vt = MachineObject::parse_vt_tray(obj, j_vt["vt_tray"]);
            vt.id = std::to_string(VIRTUAL_TRAY_MAIN_ID);
            if (obj->vt_slot.empty()) { obj->vt_slot.push_back(vt); }
            else { obj->vt_slot[0] = vt; }
        }
    }
}

// nozzle
void apply_nozzle_snapshot(MachineObject* obj, const QDSStatusSnapshot& s)
{
    if (!obj) { return; }
    DevNozzleSystem* nozzle_system = obj->GetNozzleSystem();
    if (!nozzle_system) { return; }

    constexpr float kDefaultNozzleDiameter = 0.4f;
    const float     diameter = s.nozzle_diameter > 0.f ? s.nozzle_diameter : kDefaultNozzleDiameter;

    const auto& ext_nozzles = nozzle_system->GetExtNozzles();
    if (ext_nozzles.size() == 1) {
        const DevNozzle& current = ext_nozzles.begin()->second;
        if (current.IsHotend() && std::fabs(current.GetNozzleDiameter() - diameter) < 1e-3) { return; }
    }

    nozzle_system->SetSupportNozzleRack(false);

    json  device     = json::object();
    json& j_nozzle   = device["nozzle"];
    j_nozzle["info"] = json::array();

    json j_item;
    j_item["id"]       = 0;
    j_item["diameter"] = diameter;
    j_item["type"]     = "undefine";
    j_item["stat"]     = 0;
    j_nozzle["info"].push_back(std::move(j_item));

    DevNozzleSystemParser::ParseV2_0(device, nozzle_system);
}

// fan
void apply_fan_snapshot(MachineObject* obj, const QDSStatusSnapshot& s){
    obj->GetFan()->ParseV1_0(json{{"fan_gear", s.fan_gear}});

    json duct;
    duct["modeCur"] = int(AIR_DUCT::AIR_DUCT_COOLING_FILT);
    duct["subMode"] = 0;

    json cooling;
    cooling["modeId"] = int(AIR_DUCT::AIR_DUCT_COOLING_FILT);
    for (int id : {int(AIR_FUN::FAN_COOLING_0_AIRDOOR),
                    int(AIR_FUN::FAN_REMOTE_COOLING_0_IDX),
                    int(AIR_FUN::FAN_CHAMBER_0_IDX),
                    int(AIR_FUN::FAN_HEAT_BREAK_1_IDX)}) {
        cooling["ctrl"].push_back(id << 4);
    }
    // Heat row: chamber fan running => keep it out of "off" so the existing
    // update_mode() rule renders it as "Auto"; stopped => "Off".
    if (s.chamber_fan_speed <= 0.f) {
        cooling["off"].push_back(int(AIR_FUN::FAN_INNNER_LOOP_FAN_0_IDX) << 4);
    }
    duct["modeList"].push_back(cooling);

    // fan_gear bytes are 0-255; ParseV3_0 stores state as-is and the popup
    // renders gear 0-10 via state / 10, so pass a 0-100 percentage.
    const auto to_percent = [](int raw) {
        return int(std::lround(raw / 25.5 * 10.0));
    };
    const int ids[]  = {int(AIR_FUN::FAN_COOLING_0_AIRDOOR),
                        int(AIR_FUN::FAN_REMOTE_COOLING_0_IDX),
                        int(AIR_FUN::FAN_CHAMBER_0_IDX),
                        int(AIR_FUN::FAN_INNNER_LOOP_FAN_0_IDX)};
    const int raws[] = {obj->GetFan()->GetCoolingFanSpeed(),
                        obj->GetFan()->GetBigFan1Speed(),
                        obj->GetFan()->GetBigFan2Speed(),
                        0};
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        json part;
        part["id"]    = ids[i] << 4;
        part["func"]  = ids[i];
        part["state"] = to_percent(raws[i]);
        part["range"] = 0;
        duct["parts"].push_back(part);
    }
    obj->GetFan()->ParseV3_0(json{{"airduct", duct}});

}

void apply_snapshot(MachineObject* obj, const QDSStatusSnapshot& s)
{
    if (!obj) { return; }

    obj->qds_link_state = s.link_state;
    obj->m_is_online    = s.online;

    obj->print_status         = s.print_status;
    obj->mc_print_percent     = s.progress;
    //lp02
    obj->mc_left_time         = s.remaining_time;
    obj->subtask_name         = s.gcode_file;
    obj->qds_thumbnail_url = s.thumbnail_url;
    obj->qds_print_stage = s.print_stage;
    obj->qds_print_total_time = s.print_total_time;
    obj->qds_filament_weight = s.filament_weight;
    
    obj->curr_layer           = s.cur_layer;
    obj->total_layers         = s.total_layer;
    obj->is_support_layer_num = s.total_layer > 0;
    obj->m_plate_index        = s.plate_index;
    obj->is_local_transitioned = s.is_local_transitioned;
    obj->is_enable_polar_cooler = s.enable_polar_cooler;
    if (const DevConfig* dev_config = obj->GetConfig()) {
        obj->is_support_timelapse = dev_config->SupportTimelapse();
    }
    if (!s.gcode_file.empty()) { obj->m_gcode_file = s.gcode_file; }

    //lp02
    obj->printing_speed_mag = s.speed_percent;
    static constexpr int percents[] = {50, 100, 124, 166};
    int level = 0;
    for (int i = 1; i < 4; ++i) {
        if (std::abs(s.speed_percent - percents[i]) <
            std::abs(s.speed_percent - percents[level]))
            level = i;
    }
    DevPrintOptionsParser::ParseDetectionV1_0(
        obj->GetPrintOptions(),
        json{{"spd_lvl", level + 1}});

    obj->frame_temp = s.chamber_temp;
    obj->GetLamp()->SetChamberLight(s.case_light ? DevLamp::LIGHT_EFFECT_ON : DevLamp::LIGHT_EFFECT_OFF);

    if (s.nozzle_temp_range.size() == 2 && obj->nozzle_temp_range != s.nozzle_temp_range) {
        obj->nozzle_temp_range = s.nozzle_temp_range;
    }
    if (s.bed_temp_range.size() == 2 && obj->bed_temp_range != s.bed_temp_range) {
        obj->bed_temp_range = s.bed_temp_range;
    }

    if (DevBed* bed = obj->GetBed()) { bed->SetQDSTemp(s.bed_temp, s.bed_target); }
    if (std::shared_ptr<DevChamber> chamber = obj->GetChamber()) {
        chamber->SetQDSTemp(s.chamber_temp, s.chamber_target);
        const bool qds_has_chamber = s.chamber_temp != 0.f || s.chamber_target != 0.f;
        const bool has_chamber  = chamber->HasChamber() || qds_has_chamber;
        const bool temp_display = chamber->SupportChamberTempDisplay() || qds_has_chamber;
        chamber->SetQDSSupport(has_chamber, temp_display, true);
    }
    if (DevExtderSystem* extder_system = obj->GetExtderSystem()) {
        extder_system->SetQDSNozzleTemp(MAIN_EXTRUDER_ID, static_cast<int>(std::lround(s.nozzle_temp)),
                                        static_cast<int>(std::lround(s.nozzle_target)));
        extder_system->SetQDSNozzleDiameter(MAIN_EXTRUDER_ID, s.nozzle_diameter);
        //lp02
        extder_system->SetQDSHasFilament(MAIN_EXTRUDER_ID, s.extruder_has_filament);
    }

    const std::chrono::system_clock::time_point now = std::chrono::system_clock::now();
    obj->last_update_time                           = now;
    obj->last_push_time                             = now;
    if (obj->m_push_count < 1000000) { obj->m_push_count++; }
    if (obj->m_full_msg_count < 1000000) { obj->m_full_msg_count++; }
    obj->is_support_remote_dry = true;

    apply_ams_snapshot(obj, s);
    apply_nozzle_snapshot(obj, s);
    apply_fan_snapshot(obj, s);
}

void call_after_safe(std::function<void()> fn)
{
    wxApp* app = wxTheApp;
    if (app != nullptr && wxEventLoopBase::GetActive() != nullptr) { app->CallAfter(std::move(fn)); }
}

struct LocalConfigMark
{
    const MachineObject* obj = nullptr;
    std::string          model;
    std::string          firmware;
};

std::mutex                            s_local_config_mtx;
std::map<std::string, LocalConfigMark> s_local_config_applied; // dev_id -> last applied profile

void ensure_local_config_applied(MachineObject* obj, const std::string& model_id, const std::string& firmware_version)
{
    if (obj == nullptr || model_id.empty()) { return; }

    {
        std::lock_guard<std::mutex> lock(s_local_config_mtx);
        LocalConfigMark&            mark = s_local_config_applied[obj->get_dev_id()];
        if (mark.obj == obj && mark.model == model_id && mark.firmware == firmware_version) { return; }
        mark = LocalConfigMark{ obj, model_id, firmware_version };
    }

    GUI::apply_local_printer_config(model_id, firmware_version, obj->GetConfig());
}

//y89 a detached device gets a brand new MachineObject when it is attached again, so drop the pair
void forget_local_config_applied(const std::string& dev_id)
{
    std::lock_guard<std::mutex> lock(s_local_config_mtx);
    s_local_config_applied.erase(dev_id);
}

} // namespace

MachineObject* qds_bridge_attach_device(const GUI::QDSDevice& dev)
{
    if (!wxThread::IsMain()) {
        const QDSStatusSnapshot snapshot = take_snapshot(dev);
        const std::string       dev_id   = dev.m_id;
        const std::string       model_id         = snapshot.printer_type;
        const std::string       firmware_version = dev.m_firmware_version;
        call_after_safe([dev_id, model_id, firmware_version, snapshot]() {
            DeviceManager* manager = GUI::wxGetApp().getDeviceManager();
            if (!manager) { return; }
            MachineObject* obj = manager->insert_qds_device(dev_id, snapshot.dev_name, snapshot.dev_ip, snapshot.printer_type, snapshot.is_net_device);
            if (obj) {
                ensure_local_config_applied(obj, model_id, firmware_version);
                apply_snapshot(obj, snapshot);
            }
        });
        return nullptr;
    }

    DeviceManager* manager = GUI::wxGetApp().getDeviceManager();
    if (!manager) { return nullptr; }

    MachineObject* obj = manager->insert_qds_device(dev.m_id, dev.m_name, dev.m_ip,
                                                    dev.m_model_id.empty() ? dev.m_type : dev.m_model_id, dev.is_net_device);
    if (obj) {
        ensure_local_config_applied(obj, obj->printer_type, dev.m_firmware_version);
        apply_snapshot(obj, take_snapshot(dev));
        obj->m_push_count     = 0;
        obj->m_full_msg_count = 0;
    }
    return obj;
}

void qds_bridge_sync_device(const GUI::QDSDevice& dev)
{
    const std::string dev_id = dev.m_id;
    if (dev_id.empty()) { return; }

    const QDSStatusSnapshot snapshot = take_snapshot(dev);

    auto push = [dev_id, snapshot]() {
        DeviceManager* manager = GUI::wxGetApp().getDeviceManager();
        if (!manager) { return; }
        MachineObject* obj = manager->get_local_machine(dev_id);
        if (!obj || !obj->is_qds_device) { return; }
        ensure_local_config_applied(obj, snapshot.printer_type, snapshot.firmware_version);
        apply_snapshot(obj, snapshot);
        //lp02
        if (!GUI::wxGetApp().qdsdevmanager || !GUI::wxGetApp().plater() || !GUI::wxGetApp().preset_bundle)
            return;
        auto device = GUI::wxGetApp().qdsdevmanager->getSelectedDevice();
        if (!device || device->m_id != dev_id || !device->box_is_update.exchange(false))
            return;
        GUI::wxGetApp().sidebar().load_ams_list(obj);
    };

    if (wxThread::IsMain()) { push(); }
    else { call_after_safe(std::move(push)); }
}

void qds_bridge_detach_device(const std::string& dev_id)
{
    if (dev_id.empty()) { return; }

    forget_local_config_applied(dev_id);

    if (!wxThread::IsMain()) {
        call_after_safe([dev_id]() {
            if (DeviceManager* manager = GUI::wxGetApp().getDeviceManager()) { manager->erase_qds_device(dev_id); }
        });
        return;
    }

    if (DeviceManager* manager = GUI::wxGetApp().getDeviceManager()) { manager->erase_qds_device(dev_id); }
}

void qds_bridge_select_device(const std::string& dev_id)
{
    auto push = [dev_id]() {
        DeviceManager* manager = GUI::wxGetApp().getDeviceManager();
        if (!manager) { return; }
        if (dev_id.empty()) {
            manager->clear_qds_selected_machine();
            return;
        }
        manager->set_selected_machine(dev_id);
    };

    if (wxThread::IsMain()) { push(); }
    else { call_after_safe(std::move(push)); }
}

} // namespace Slic3r
