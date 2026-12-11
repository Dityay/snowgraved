#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "algos.h"
#include "config.h"
#include "crypto.h"
#include "devices.h"
#include "idle_fps.h"
#include "mi_thermald.h"
#include "sysfs.h"
#include "thermal_sensors.h"

namespace fs = std::filesystem;
using namespace snowgraved;

namespace {

std::string temp_dir(const std::string& tag) {
    fs::path p = fs::temp_directory_path() / ("snowgraved_test_" + tag);
    fs::remove_all(p);
    fs::create_directories(p);
    return p.string();
}

void write_file(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary);
    ofs.write(s.data(), static_cast<std::streamsize>(s.size()));
}

std::string read_file(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

void test_crypto_and_rom_configs() {
    std::string sample = "[A]\ntrig\t1 2 3\n";
    std::vector<uint8_t> plain(sample.begin(), sample.end());
    auto enc = crypto::encrypt_for_test(plain);
    std::vector<uint8_t> dec;
    std::string err;
    assert(crypto::decrypt(enc, dec, err));
    assert(dec == plain);

    // Verify real ROM global configs if present on this machine.
    const std::string rom_etc = "/home/butterscotch/Downloads/MIO-KITCHEN-4.1.5-linux/coslite/vendor/etc";
    if (fs::exists(rom_etc + "/thermal-gl-normal.conf")) {
        std::string txt;
        assert(config::load_text(rom_etc + "/thermal-gl-normal.conf", txt, err));
        auto cfg = config::parse_thermal(txt);
        assert(!cfg.sections.empty());
        bool found_virtual = false;
        for (const auto& s : cfg.sections) {
            if (s.name == "VIRTUAL-SENSOR") found_virtual = true;
        }
        assert(found_virtual);
    }
    if (fs::exists(rom_etc + "/thermal-map-global.conf")) {
        std::string txt;
        assert(config::load_text(rom_etc + "/thermal-map-global.conf", txt, err));
        auto entries = config::parse_thermal_map(txt);
        bool has_700 = false;
        for (const auto& [idx, file] : entries) {
            if (idx == 700 && file == "thermal-gl-cgame.conf") has_700 = true;
        }
        assert(has_700);
    }
}

void test_config_parsers() {
    auto tcfg = config::parse_thermal(
        "[A]\nalgo_type\tss\nsensor\tS0\ndevice\tcpu0+cpu1\ntrig\t1 2 3\ntarget\t10+11 20+21 30+31\n");
    assert(tcfg.sections.size() == 1);
    assert(tcfg.sections[0].name == "A");
    assert(tcfg.sections[0].get("algo_type") == "ss");
    assert((tcfg.sections[0].ints("trig") == std::vector<int64_t>{1, 2, 3}));
    assert((tcfg.sections[0].plus_words("device") == std::vector<std::string>{"cpu0", "cpu1"}));

    auto rmap = config::parse_region_map("1.20.3:thermal-map-global.conf\n# c\n1.10.1:thermal-map-india.conf\n");
    assert(rmap.size() == 2);
    assert(rmap[0].first == "1.20.3");
    assert(rmap[0].second == "thermal-map-global.conf");

    auto tmap = config::parse_thermal_map("[0:thermal-gl-normal.conf]\n[700:thermal-gl-cgame.conf]\n[bad]\n");
    assert(tmap.size() == 2);
    assert(tmap[1].first == 700 && tmap[1].second == "thermal-gl-cgame.conf");

    auto devs = config::parse_devices("# x\n[\nname:gpu\ncooling_name:gpu\ndef_target:0\nselect_higher:1\n]\n");
    assert(devs.size() == 1);
    assert(devs[0].name == "gpu");
    assert(devs[0].select_higher);
}

void test_algos() {
    auto cfg = config::parse_thermal(
        "[M]\nalgo_type monitor\nsensor S\ndevice d\ntrig 10 20\nclr 8 18\ntarget 1 2\n");
    auto algo = algos::Algo::from_config(cfg).at(0);
    std::vector<bool> state(algo.count(), false);
    assert(algos::monitor_level(algo, state, 9, 2) == -1);
    assert(algos::monitor_level(algo, state, 15, 2) == 0);
    assert(algos::monitor_level(algo, state, 25, 2) == 1);
    assert(algos::monitor_level(algo, state, 19, 2) == 1);
    assert(algos::monitor_level(algo, state, 17, 2) == 0);

    auto rcfg = config::parse_thermal(
        "[R]\nalgo_type monitor\nsensor S\ndevice d\ntrig 1 3\nclr 2 4\ntarget 10 20\nreverse 1\n");
    auto ralgo = algos::Algo::from_config(rcfg).at(0);
    std::vector<bool> rstate(ralgo.count(), false);
    assert(algos::monitor_level(ralgo, rstate, 0, 2) == 0);
    assert(algos::monitor_level(ralgo, rstate, 3, 2) == 1);
    assert(algos::monitor_level(ralgo, rstate, 2, 2) == 1);
    assert(algos::monitor_level(ralgo, rstate, 4, 2) == 2);

    std::vector<int64_t> levels = {2572800, 2188800, 1920000};
    int64_t last = 0;
    assert(algos::ss_target(1920000, 0, levels, last) == 2188800);
    assert(last == 1);
    assert(algos::ss_target(1920000, 0, levels, last) == 1920000);
    assert(last == 2);
    last = 0;
    assert(algos::ss_target(0, 0, levels, last) == 2572800);
    last = 0;
    assert(algos::ss_target(3000000, 42, levels, last) == 42);

    auto scfg = config::parse_thermal("[S]\nalgo_type ss\nsensor S\ndevice d\ntrig 10 20 30\ntarget 1 2 3\n");
    auto salgo = algos::Algo::from_config(scfg).at(0);
    assert(algos::threshold_level(salgo, 5, 3) == -1);
    assert(algos::threshold_level(salgo, 10, 3) == 0);
    assert(algos::threshold_level(salgo, 25, 3) == 1);
    assert(algos::threshold_level(salgo, 35, 3) == 2);

    assert((algos::parse_targets("1+2 3+4") == std::vector<std::vector<int64_t>>{{1, 2}, {3, 4}}));
    assert(algos::sic_output(20000, 25000, 24000, 23000, 0, 1000, 0, 1000, 2000, 1000) == 1000);
    assert(algos::sic_output(30000, 25000, 24000, 23000, 0, 1000, 0, 1000, 10000, 0) == 6000);

    auto sic_cfg = config::parse_thermal(
        "[S]\nalgo_type sic\nsensor s\ndevice d\ntrig 10 20 30 40\nclr 5 15 25 35\n"
        "target 0 1000 500 2000\nmax 10 20 30 40\nmin 1 2 3 4\n");
    auto sicalgo = algos::Algo::from_config(sic_cfg).at(0);
    auto [mx, mn] = algos::sic_limits(sicalgo, 1, 0);
    assert((mx == std::vector<int64_t>{10, 20, 20, 20}));
    assert((mn == std::vector<int64_t>{1, 2, 2, 4}));
}

void test_devices() {
    std::string root = temp_dir("devices");
    fs::path limits = fs::path(root) / "sys/class/thermal/thermal_message/cpu_limits";
    fs::path cpufreq = fs::path(root) / "sys/devices/system/cpu/cpu0/cpufreq";
    fs::path online1 = fs::path(root) / "sys/devices/system/cpu/cpu1/online";
    fs::path cdev0 = fs::path(root) / "sys/class/thermal/cooling_device0";
    write_file(limits, "");
    write_file(cpufreq / "scaling_available_frequencies", "2000000 1000000\n");
    write_file(cpufreq / "scaling_boost_frequencies", "3000000\n");
    write_file(online1, "1\n");
    write_file(cdev0 / "type", "cpu-hotplug2\n");
    write_file(cdev0 / "cur_state", "0\n");

    auto store = devices::DeviceStore::create(root, {});
    store->ensure(root, "cpu0");
    store->ensure(root, "hotplug_cpu1");
    store->ensure(root, "hotplug_cpu2");
    assert((store->levels("cpu0") == std::vector<int64_t>{3000000, 2000000, 1000000}));

    int64_t eff = 0;
    std::string err;
    assert(store->set_target("cpu0", 2000000, false, eff, err));
    assert(eff == 2000000);
    assert(read_file(limits) == "cpu0 2000000");

    // hotplug_cpu1 fallback: target=1 means offline -> writes "0" to cpu1/online
    assert(store->set_target("hotplug_cpu1", 1, false, eff, err));
    assert(read_file(online1) == "0");
    assert(store->set_target("hotplug_cpu1", 0, false, eff, err));
    assert(read_file(online1) == "1");

    // hotplug_cpu2 via cooling_device cpu-hotplug2: writes "1" directly to cur_state
    assert(store->set_target("hotplug_cpu2", 1, false, eff, err));
    assert(read_file(cdev0 / "cur_state") == "1");

    // select_lower / select_higher arbitration
    config::DeviceConfig dlow{"lower", std::nullopt, std::string("low"), 100, false};
    config::DeviceConfig dhigh{"higher", std::nullopt, std::string("high"), 100, true};
    config::DeviceConfig dbatt{"battery", std::nullopt, std::string("batt"), 0, true};
    write_file(fs::path(root) / "low", "0");
    write_file(fs::path(root) / "high", "0");
    write_file(fs::path(root) / "batt", "0");
    write_file(fs::path(root) / "sys/class/thermal/thermal_message/screen_state", "1");

    auto agg = devices::DeviceStore::create(root, {dlow, dhigh, dbatt});
    assert(agg->set_target_for(1, "lower", 200, false, eff, err) && eff == 100);
    assert(agg->set_target_for(2, "lower", 50, false, eff, err) && eff == 50);
    assert(read_file(fs::path(root) / "low") == "50");

    assert(agg->set_target_for(1, "higher", 200, false, eff, err) && eff == 200);
    assert(agg->set_target_for(2, "higher", 300, false, eff, err) && eff == 300);
    assert(read_file(fs::path(root) / "high") == "300");

    assert(agg->set_target("battery", 900, false, eff, err) && eff == 9);
    assert(read_file(fs::path(root) / "batt") == "9");
    write_file(fs::path(root) / "sys/class/thermal/thermal_message/screen_state", "0");
    assert(agg->set_target("battery", 900, false, eff, err) && eff == 0);
    assert(read_file(fs::path(root) / "batt") == "0");

    fs::remove_all(root);
}

void test_sensors_and_base_inheritance() {
    std::string root = temp_dir("sensors");
    write_file(fs::path(root) / "sys/class/thermal/thermal_zone0/type", "cpu_therm\n");
    write_file(fs::path(root) / "sys/class/thermal/thermal_zone0/temp", "40000\n");
    write_file(fs::path(root) / "sys/class/thermal/thermal_message/board_sensor_temp_comp", "5\n");

    auto base_cfg = config::parse_thermal(
        "[VIRTUAL-SENSOR]\nalgo_type Virtual\nsensors cpu_therm battery\nweight 500 500\n"
        "weight_sum 1000\ncompensation 5\n");
    // Profile without VIRTUAL-SENSOR (like thermal-gl-cgame.conf)
    auto cgame_cfg = config::parse_thermal(
        "[GLOBAL-CGAME-SS-CPU0]\nalgo_type ss\nsensor VIRTUAL-SENSOR\ndevice cpu0\ntrig 43000\ntarget 1804800\n");

    auto store = thermal_sensors::SensorStore::create(
        root, cgame_cfg, std::make_shared<sysfs::RawCache>(), base_cfg.sections);
    assert(store->contains("VIRTUAL-SENSOR"));
    assert(!store->contains("battery"));

    // Late-appearing battery zone
    write_file(fs::path(root) / "sys/class/thermal/thermal_zone60/type", "battery\n");
    write_file(fs::path(root) / "sys/class/thermal/thermal_zone60/temp", "42000\n");
    store->reset_rescan_timer_for_test();

    int64_t val = 0;
    std::string err;
    assert(store->read("battery", val, err) && val == 42000);
    assert(store->read("VIRTUAL-SENSOR", val, err) && val == 41010);

    fs::remove_all(root);
}

void test_abx_and_idle_fps_parsers() {
    const std::vector<uint8_t> sample = {
        0x2f, 0x00, 0x04, 0x00, 0x18, 'h', 'i', 'g', 'h', '_', 'p', 'e', 'r', 'f',
        'o',  'r',  'm',  'a',  'n',  'c', 'e', '_', 'm', 'o', 'd', 'e', '_', 'o',
        'n',  0x2f, 0x00, 0x05, 0x00, 0x01, '1', 0x2f, 0x00, 0x06,
    };
    assert(mi_thermald::abx_setting_value(sample, "high_performance_mode_on") == "1");
    assert(!mi_thermald::abx_setting_value(sample, "low_power").has_value());

    std::string xml =
        "<settings version=\"-1\">\n"
        "  <setting id=\"1\" name=\"oplus_customize_screen_refresh_rate\" value=\"0\" package=\"com.android.settings\" />\n"
        "  <setting id=\"2\" name=\"high_performance_mode_on\" value=\"1\" package=\"android\" />\n"
        "</settings>\n";
    std::vector<uint8_t> xml_bytes(xml.begin(), xml.end());
    assert(mi_thermald::abx_setting_value(xml_bytes, "oplus_customize_screen_refresh_rate") == "0");
    assert(mi_thermald::abx_setting_value(xml_bytes, "high_performance_mode_on") == "1");
    assert(!mi_thermald::abx_setting_value(xml_bytes, "missing_key").has_value());

    std::string touch_proc =
        "I: Bus=0019 Vendor=0001 Product=0001 Version=0100\n"
        "N: Name=\"gpio-keys\"\n"
        "H: Handlers=event0\n"
        "B: PROP=0\n\n"
        "I: Bus=0018 Vendor=0000 Product=0000 Version=0000\n"
        "N: Name=\"goodix_ts\"\n"
        "H: Handlers=event7 cpufreq\n"
        "B: PROP=2\n";
    assert(idle_fps::find_touch_event(touch_proc) == "event7");

    std::string pwr_proc =
        "N: Name=\"pmic_pwrkey\"\nH: Handlers=event2\n\n"
        "N: Name=\"pmic_pwrkey_bark\"\nH: Handlers=event5\n";
    assert(idle_fps::find_pwrkey_event(pwr_proc) == "event2");

    assert(idle_fps::parse_gpu_busy_pct(" 302647 1004619\n") == 30);
    assert(idle_fps::parse_gpu_busy_pct(" 0 0\n") == 0);

    // MMKV append-only last-write-wins string reader + OplusGames JSON parser.
    std::vector<uint8_t> mmkv_empty;
    assert(!mi_thermald::mmkv_string_value(mmkv_empty, "k").has_value());

    std::vector<uint8_t> mmkv = {0, 0, 0, 0};
    auto append_kv = [&](const std::string& k, const std::string& v) {
        mmkv.push_back(static_cast<uint8_t>(k.size()));
        mmkv.insert(mmkv.end(), k.begin(), k.end());
        uint8_t slen = static_cast<uint8_t>(v.size());
        mmkv.push_back(static_cast<uint8_t>(slen + 1));  // val_len
        mmkv.push_back(slen);
        mmkv.insert(mmkv.end(), v.begin(), v.end());
    };
    const std::string gkey = "com.roblox.client_suffix_perf_mode";
    append_kv(gkey, "{\"1\":{\"applied\":true,\"mode\":1}}");
    append_kv("other_key", "abc");
    append_kv(gkey, "{\"2\":{\"applied\":true,\"mode\":2},\"0\":{\"applied\":false,\"mode\":0}}");
    uint32_t plen = static_cast<uint32_t>(mmkv.size() - 4);
    mmkv[0] = static_cast<uint8_t>(plen & 0xFF);
    mmkv[1] = static_cast<uint8_t>((plen >> 8) & 0xFF);
    mmkv[2] = static_cast<uint8_t>((plen >> 16) & 0xFF);
    mmkv[3] = static_cast<uint8_t>((plen >> 24) & 0xFF);
    auto got = mi_thermald::mmkv_string_value(mmkv, gkey);
    assert(got.has_value());
    assert(mi_thermald::parse_oplus_game_perf_mode(*got) == 2);
    assert(mi_thermald::mmkv_string_value(mmkv, "other_key") == "abc");
    assert(!mi_thermald::mmkv_string_value(mmkv, "missing").has_value());
    assert(mi_thermald::parse_oplus_game_perf_mode("{\"0\":{\"applied\":true,\"mode\":0}}") == 0);
}

void test_sconfig_override_parser() {
    using mi_thermald::parse_sconfig_override;
    assert(!parse_sconfig_override(std::nullopt).has_value());
    assert(!parse_sconfig_override(std::string("")).has_value());
    assert(!parse_sconfig_override(std::string("   \n")).has_value());
    assert(parse_sconfig_override(std::string("0")) == 0);
    assert(parse_sconfig_override(std::string("5")) == 5);
    assert(parse_sconfig_override(std::string(" 10 \n")) == 10);
    assert(parse_sconfig_override(std::string("2048")) == 2048);  // 0x800 upper bound
    assert(!parse_sconfig_override(std::string("2049")).has_value());
    assert(!parse_sconfig_override(std::string("-1")).has_value());
    assert(!parse_sconfig_override(std::string("abc")).has_value());
    assert(!parse_sconfig_override(std::string("10x")).has_value());
    assert(!parse_sconfig_override(std::string("1 0")).has_value());
    assert(!parse_sconfig_override(std::string("999999999999999999999")).has_value());
}

}  // namespace

int main() {
    test_crypto_and_rom_configs();
    test_config_parsers();
    test_algos();
    test_devices();
    test_sensors_and_base_inheritance();
    test_abx_and_idle_fps_parsers();
    test_sconfig_override_parser();
    std::printf("All 7 host test suites passed.\n");
    return 0;
}
