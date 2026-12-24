// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_cfs.h"
#include "ams_backend_cfs_split_common.h"

TEST_CASE("CFS Endless Spool switch follows the box-reported state", "[ams][cfs][endless_spool]") {
    // Boot reports every unit down; Up is the delta that connects one.
    enum class Step { Boot, Up, Full, RejectedOff, Restart, Fork, ForkDelta };
    struct Row {
        const char* name;
        int auto_refill; // -1 = the frames never carry it
        std::vector<Step> steps;
        EndlessSpoolEnabled enabled;
    };
    using On = EndlessSpoolEnabled;
    const Row row = GENERATE(
        Row{"no frame yet", 1, {}, On::Unknown}, Row{"a stock frame", 1, {Step::Full}, On::On},
        Row{"switched off", 0, {Step::Full}, On::Off},
        Row{"boot frame's on survives the unit coming up", 1, {Step::Boot, Step::Up}, On::On},
        Row{"boot frame's off survives it", 0, {Step::Boot, Step::Up}, On::Off},
        Row{"never carried", -1, {Step::Boot, Step::Up}, On::Unknown},
        Row{"a delta omitting it keeps it", 1, {Step::Full, Step::Up}, On::On},
        Row{"a restart forgets it", 1, {Step::Full, Step::Restart}, On::Unknown},
        Row{"a send Klipper rejects changes nothing", 1, {Step::Full, Step::RejectedOff}, On::On},
        Row{"a Fork slot delta keeps it", 1, {Step::Fork, Step::ForkDelta}, On::On});
    INFO(row.name);

    helix::test::StartedBackend<CfsAutoRefillHelper> backend;
    json full = make_runout_box(0);
    if (row.auto_refill < 0) {
        full.erase("auto_refill");
    } else {
        full["auto_refill"] = row.auto_refill;
    }
    for (Step step : row.steps) {
        if (step == Step::Boot) {
            backend.fire_status(make_cfs_notification(make_boot_box_all_units_down(full)));
        } else if (step == Step::Up) {
            backend.fire_status(make_cfs_notification(make_unit_up_delta(full)));
        } else if (step == Step::Full) {
            backend.fire_status(make_cfs_notification(full));
        } else if (step == Step::RejectedOff) {
            backend.reject = true;
            REQUIRE(backend.set_endless_spool_enabled(false).success());
            drain_calib_queue();
            REQUIRE(backend.captured.back() == "BOX_ENABLE_AUTO_REFILL ENABLE=0");
        } else if (step == Step::Restart) {
            CfsTestAccess::call_on_started(backend);
        } else if (step == Step::Fork) {
            backend.fire_status(make_cfs_notification(make_flat_fork_box()));
        } else {
            json delta = make_flat_fork_box();
            delta.erase("runout_swap_enabled");
            delta["slots"][2]["present"] = false;
            backend.fire_status(make_cfs_notification(delta));
        }
    }

    const auto caps = backend.get_endless_spool_capabilities();
    CHECK(caps.enabled == row.enabled);
    // A restart forgets whether the bit was reported, not the last value in the system info.
    if (row.steps.empty() || row.steps.back() != Step::Restart) {
        CHECK(backend.get_system_info().endless_spool_enabled == (row.enabled == On::On));
    }
    CHECK_FALSE(find_action(backend, "toggle_auto_refill").has_value());
    if (row.enabled == On::Unknown) {
        CHECK(caps.restriction == EndlessSpoolRestriction::NotReady);
    }
    if (row.steps.empty()) {
        CHECK(caps.editability == EndlessSpoolEditability::ReadOnly);
        CHECK_FALSE(caps.switchable);
        CHECK_FALSE(backend.set_endless_spool_enabled(true).success());
    } else if (row.steps.front() == Step::Full && row.enabled != On::Unknown) {
        CHECK(caps.switchable);
        CHECK(caps.restriction == EndlessSpoolRestriction::FirmwareManaged);
    }
}

TEST_CASE("CFS Endless Spool switch speaks the box module's dialect",
          "[ams][cfs][flat][endless_spool]") {
    helix::test::StartedBackend<CfsAutoRefillHelper> backend;
    auto enabled = [&] { return backend.get_endless_spool_capabilities().enabled; };
    auto set = [&](bool on) {
        backend.captured.clear();
        REQUIRE(backend.set_endless_spool_enabled(on).success());
        drain_calib_queue();
    };

    SECTION("stock: the sent state shows until the box reports its own") {
        const json full = make_runout_box(0);
        backend.fire_status(make_cfs_notification(full));
        set(true);
        CHECK(backend.captured == std::vector<std::string>{"BOX_ENABLE_AUTO_REFILL ENABLE=1"});
        set(false);
        CHECK(backend.captured == std::vector<std::string>{"BOX_ENABLE_AUTO_REFILL ENABLE=0"});
        CHECK(enabled() == EndlessSpoolEnabled::Off);
        backend.fire_status(make_cfs_notification(make_unit_up_delta(full)));
        CHECK(enabled() == EndlessSpoolEnabled::Off);
        backend.fire_status(make_cfs_notification(json{{"auto_refill", 1}}));
        CHECK(enabled() == EndlessSpoolEnabled::On);
    }

    SECTION("the identified fork sends its runout-swap setter") {
        backend.fire_status(make_cfs_notification(make_flat_fork_box()));
        set(false);
        CHECK(backend.captured == std::vector<std::string>{"_BOX_SET_RUNOUT_SWAP ENABLE=0"});
        CHECK(enabled() == EndlessSpoolEnabled::Off);
    }

    SECTION("an unidentified flat module is refused and sent nothing") {
        json box = make_flat_fork_box();
        box.erase("api_version");
        backend.fire_status(make_cfs_notification(box));
        backend.captured.clear();
        CHECK_FALSE(backend.get_endless_spool_capabilities().switchable);
        CHECK_FALSE(backend.set_endless_spool_enabled(true).success());
        CHECK(backend.captured.empty());
    }
}

// Bypass declaration lifetime — what actually means "the CFS took the feed back"
//
// Field evidence, K2 Plus 2026-08-18. Bypass was declared (BOX_ENABLE_CFS_PRINT
// ENABLE=0) at 23:13 and restored cleanly across a restart at 00:34 with the box
// still reporting enable=0. By the next restart `enable` had returned to 1 with
// no host command in between: no BOX_ENABLE_CFS_PRINT anywhere in klippy.log, no
// disable_bypass() in ours, and the prints in that window were plain Moonraker
// start_print calls from Fluidd, which runs nothing vendor-specific. The box
// re-arms itself.
//
// Dropping the declaration on `enable` alone therefore threw bypass away on the
// first full frame after every restart (partial frames omit the field, so it only
// ever bit at startup) while the external spool was still feeding the nozzle.

TEST_CASE("CFS with no unit on the bus feeds only the external spool", "[ams][cfs][bypass][1904]") {
    helix::test::StartedBackend<CfsRemapHelper> cfs;
    CfsTestAccess::answer_unit_registration(cfs, json::object());

    cfs.fire_status(make_cfs_notification(make_empty_bus_box()));
    REQUIRE(cfs.get_system_info().units.empty());

    SECTION("an empty bus is external-spool-only, bypass with no declaration") {
        const auto info = cfs.get_system_info();
        CHECK(info.external_spool_only);
        CHECK_FALSE(CfsTestAccess::bypass_declared(cfs));
        CHECK(cfs.is_bypass_active());
        CHECK_FALSE(cfs.requires_slot_selection_for_load());
        // Nothing to switch between: the toggle has no other side.
        CHECK_FALSE(info.supports_bypass);
    }

    SECTION("the toolhead sensor decides whether the spool is loaded") {
        CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/true);
        cfs.fire_status(json{{"params", json::array({json::object(), 0})}});
        CHECK(cfs.get_system_info().current_slot == helix::ui::kExternalSpoolSlot);

        CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/false);
        cfs.fire_status(json{{"params", json::array({json::object(), 0})}});
        CHECK(cfs.get_system_info().current_slot == -1);
    }

    SECTION("unload of the loaded spool runs the external-spool script") {
        CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/true);
        cfs.fire_status(json{{"params", json::array({json::object(), 0})}});
        REQUIRE(cfs.unload_filament(helix::ui::kExternalSpoolSlot).result == AmsResult::SUCCESS);
        REQUIRE(cfs.dispatched.size() == 1);
        CHECK(cfs.dispatched[0] ==
              AmsBackendCfs::bypass_unload_gcode(CfsTestAccess::macro_variant(cfs),
                                                 /*has_quit_material=*/false));
    }

    SECTION("a unit coming online ends it, loaded spool included") {
        CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/true);
        cfs.fire_status(json{{"params", json::array({json::object(), 0})}});
        REQUIRE(cfs.get_system_info().current_slot == helix::ui::kExternalSpoolSlot);

        json box =
            make_single_unit_box({"101001", "-1", "-1", "-1"}, {"01A1A1A", "-1", "-1", "-1"});
        cfs.fire_status(make_cfs_notification(box));
        const auto info = cfs.get_system_info();
        CHECK_FALSE(info.external_spool_only);
        CHECK_FALSE(cfs.is_bypass_active());
        CHECK(info.supports_bypass);
        CHECK(info.current_slot != helix::ui::kExternalSpoolSlot);
    }
}

TEST_CASE("CFS calls a printer single-spool only once the bus and printer.cfg have settled it",
          "[ams][cfs][bypass][1904][1933]") {
    // Cfg: what printer.cfg's address table has answered before the first frame.
    enum class Cfg { Unit, NoUnit, NoTable, Pending, NeverAsked };
    enum class Ev {
        Nothing,
        Startup,      // K2 Plus boot frame
        EmptyConnect, // empty bus, state "connect"
        Empty,        // empty bus
        Bare,         // empty bus, no state
        Disconnect,
        Connect,
        UnitAnswers,
        Settle,
        CfgNoUnit,
        CfgUnit
    };
    struct Step {
        Ev ev;
        bool single;
    };
    struct Row {
        const char* name;
        Cfg cfg;
        std::vector<Step> steps;
    };
    const Row row = GENERATE(
        Row{"before any box frame", Cfg::NoTable, {{Ev::Nothing, false}}},
        Row{"boot frame, then the unit answers",
            Cfg::NoTable,
            {{Ev::EmptyConnect, false}, {Ev::Nothing, false}, {Ev::UnitAnswers, false}}},
        Row{"boot frame, then disconnect",
            Cfg::NoTable,
            {{Ev::EmptyConnect, false}, {Ev::Disconnect, true}, {Ev::Connect, false}}},
        Row{"a box state without a value", Cfg::NeverAsked, {{Ev::Bare, false}}},
        Row{"registered unit waits out the boot-time empty bus",
            Cfg::Unit,
            {{Ev::Startup, false},
             {Ev::Disconnect, false},
             {Ev::UnitAnswers, false},
             {Ev::Connect, false},
             {Ev::Settle, false}}},
        Row{"empty address table", Cfg::NoUnit, {{Ev::Startup, false}, {Ev::Disconnect, true}}},
        Row{"no address table", Cfg::NoTable, {{Ev::Startup, false}, {Ev::Disconnect, true}}},
        Row{"registered unit that never answers",
            Cfg::Unit,
            {{Ev::Startup, false},
             {Ev::Disconnect, false},
             {Ev::Settle, true},
             {Ev::UnitAnswers, false}}},
        Row{"printer.cfg answers no unit",
            Cfg::Pending,
            {{Ev::Empty, false}, {Ev::CfgNoUnit, true}}},
        Row{"printer.cfg names a unit", Cfg::Pending, {{Ev::Empty, false}, {Ev::CfgUnit, false}}},
        Row{"printer.cfg never answers", Cfg::Pending, {{Ev::Empty, false}, {Ev::Settle, true}}});
    INFO(row.name);

    helix::test::StartedBackend<CfsRemapHelper> cfs;
    if (row.cfg == Cfg::Unit) {
        CfsTestAccess::answer_unit_registration(cfs, registered_unit_settings());
    } else if (row.cfg == Cfg::NoUnit) {
        CfsTestAccess::answer_unit_registration(cfs, no_unit_settings());
    } else if (row.cfg == Cfg::NoTable) {
        CfsTestAccess::answer_unit_registration(cfs, json::object());
    } else if (row.cfg == Cfg::Pending) {
        CfsTestAccess::await_unit_registration(cfs);
    }
    auto box = [&](const json& b) { cfs.fire_status(make_cfs_notification(b)); };

    for (size_t i = 0; i < row.steps.size(); ++i) {
        const Step& step = row.steps[i];
        CAPTURE(i);
        if (step.ev == Ev::Startup) {
            box(k2_plus_startup_box());
        } else if (step.ev == Ev::EmptyConnect) {
            json boot = make_empty_bus_box();
            boot["state"] = "connect";
            box(boot);
        } else if (step.ev == Ev::Empty) {
            box(make_empty_bus_box());
        } else if (step.ev == Ev::Bare) {
            json bare = make_empty_bus_box();
            bare.erase("state");
            box(bare);
        } else if (step.ev == Ev::Disconnect) {
            box(json{{"state", "disconnect"}});
        } else if (step.ev == Ev::Connect) {
            box(json{{"state", "connect"}});
        } else if (step.ev == Ev::UnitAnswers) {
            box(json{{"T1", k2_plus_t1_connected()}});
            REQUIRE_FALSE(cfs.get_system_info().units.empty());
        } else if (step.ev == Ev::Settle) {
            CfsTestAccess::expire_unit_settle(cfs);
        } else if (step.ev == Ev::CfgNoUnit) {
            CfsTestAccess::answer_unit_registration(cfs, no_unit_settings());
        } else if (step.ev == Ev::CfgUnit) {
            CfsTestAccess::answer_unit_registration(cfs, registered_unit_settings());
        }
        feed_toolhead_filament(cfs);

        if (!step.single) {
            check_not_single_spool(cfs);
            continue;
        }
        const auto info = cfs.get_system_info();
        CHECK(info.external_spool_only);
        CHECK_FALSE(info.supports_bypass);
        CHECK(cfs.is_bypass_active());
        CHECK(info.current_slot == helix::ui::kExternalSpoolSlot);
    }
}

TEST_CASE("CFS settle time running out selects the external spool with no frame after it",
          "[ams][cfs][bypass][1904][1933]") {
    helix::test::StartedBackend<CfsRemapHelper> cfs;
    CfsTestAccess::answer_unit_registration(cfs, registered_unit_settings());
    cfs.fire_status(make_cfs_notification(k2_plus_startup_box()));
    cfs.fire_status(make_cfs_notification(json{{"state", "disconnect"}}));
    feed_toolhead_filament(cfs);

    CfsTestAccess::expire_unit_settle(cfs);
    CHECK(cfs.is_bypass_active());

    // A unit answering late takes over again, bypass still offered.
    cfs.fire_status(make_cfs_notification(json{{"T1", k2_plus_t1_connected()}}));
    CHECK(cfs.get_system_info().supports_bypass);
}

TEST_CASE("CFS with no registered unit stays single-spool across Refresh RFID",
          "[ams][cfs][bypass][1904][1933]") {
    // The action re-queries the box; that is not a new session, so it may not
    // reopen the settle window or fetch the configfile again.
    helix::test::StartedBackend<UnansweredClientCfs> cfs;
    auto& client = cfs.wire().fake_client();

    REQUIRE(configfile_queries(client) == 1);
    CfsTestAccess::answer_unit_registration(cfs, no_unit_settings());
    cfs.fire_status(make_cfs_notification(make_empty_bus_box()));
    REQUIRE(cfs.get_system_info().external_spool_only);

    REQUIRE(cfs.execute_device_action("refresh_rfid", std::any{}).result == AmsResult::SUCCESS);
    // The re-query's answer arrives as a full box frame.
    cfs.fire_status(make_cfs_notification(make_empty_bus_box()));
    CHECK(cfs.get_system_info().external_spool_only);
    CHECK(configfile_queries(client) == 1);
}

TEST_CASE("CFS with no registered unit stays single-spool across a Klipper restart",
          "[ams][cfs][bypass][1904][1933]") {
    helix::test::StartedBackend<UnansweredClientCfs> cfs;
    auto& client = cfs.wire().fake_client();
    CfsTestAccess::answer_unit_registration(cfs, no_unit_settings());
    cfs.fire_status(make_cfs_notification(make_empty_bus_box()));
    feed_toolhead_filament(cfs);
    REQUIRE(cfs.get_system_info().external_spool_only);
    REQUIRE(cfs.get_system_info().current_slot == helix::ui::kExternalSpoolSlot);

    auto check_single_spool = [&cfs] {
        const auto info = cfs.get_system_info();
        CHECK(info.external_spool_only);
        CHECK_FALSE(info.supports_bypass);
        CHECK(info.current_slot == helix::ui::kExternalSpoolSlot);
    };

    // The configfile is asked again, and the frames of a Klipper start arrive
    // before it answers: the box "None", then "disconnect".
    cfs.on_klipper_restarted();
    CHECK(configfile_queries(client) == 2);
    cfs.fire_status(make_cfs_notification(k2_plus_startup_box()));
    feed_toolhead_filament(cfs);
    check_single_spool();
    cfs.fire_status(make_cfs_notification(json{{"state", "disconnect"}}));
    check_single_spool();

    CfsTestAccess::answer_unit_registration(cfs, no_unit_settings());
    check_single_spool();
}

TEST_CASE("CFS with a registered unit gets a new settle window on a Klipper restart",
          "[ams][cfs][bypass][1904][1933]") {
    helix::test::StartedBackend<UnansweredClientCfs> cfs;
    auto& client = cfs.wire().fake_client();
    CfsTestAccess::answer_unit_registration(cfs, registered_unit_settings());
    cfs.fire_status(make_cfs_notification(make_empty_bus_box()));
    CfsTestAccess::expire_unit_settle(cfs);
    REQUIRE(cfs.get_system_info().external_spool_only);

    // A SAVE_CONFIG restart may come with the unit plugged back in.
    cfs.on_klipper_restarted();
    CHECK(configfile_queries(client) == 2);
    cfs.fire_status(make_cfs_notification(make_empty_bus_box()));
    CHECK_FALSE(cfs.get_system_info().external_spool_only);

    SECTION("the unit answering ends the wait") {
        cfs.fire_status(make_cfs_notification(json{{"T1", k2_plus_t1_connected()}}));
        check_not_single_spool(cfs);
    }
    SECTION("the new window running out ends it single-spool again") {
        CfsTestAccess::expire_unit_settle(cfs);
        CHECK(cfs.get_system_info().external_spool_only);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "CFS bypass setters refuse an empty bus, forced controls included",
                 "[ams][cfs][bypass][1904]") {
    helix::test::ForceBypassControlsGuard force;
    REQUIRE(SettingsManager::instance().get_ams_force_bypass_controls());
    helix::test::StartedBackend<CfsRemapHelper> cfs;
    CfsTestAccess::answer_unit_registration(cfs, json::object());
    cfs.fire_status(make_cfs_notification(make_empty_bus_box()));
    REQUIRE(cfs.get_system_info().external_spool_only);
    CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/true);
    cfs.fire_status(json{{"params", json::array({json::object(), 0})}});
    REQUIRE(cfs.get_system_info().current_slot == helix::ui::kExternalSpoolSlot);

    CHECK(cfs.enable_bypass().result == AmsResult::NOT_SUPPORTED);
    CHECK(cfs.disable_bypass().result == AmsResult::NOT_SUPPORTED);
    CHECK(cfs.captured.empty());
    CHECK_FALSE(CfsTestAccess::bypass_declared(cfs));
}

TEST_CASE("CFS flat: runout.chain is the loaded slot's backup edge",
          "[ams][cfs][flat][endless_spool][1464]") {
    using On = EndlessSpoolEnabled;
    struct Row {
        const char* name;
        const char* patch; // fields of the second frame
        bool whole;        // false = the patch is the whole frame
        int slot, backup;  // slot -1 = no relation at all
        On enabled;
    };
    const Row row =
        GENERATE(Row{"the chain head backs the loaded slot", "{}", true, 0, 1, On::On},
                 Row{"runout alone, bays from before",
                     R"({"runout": {"chain": [3], "loaded_slot": 0}})", false, 0, 3, On::On},
                 Row{"a delta omitting runout keeps it", R"({"temp_c": 24})", false, 0, 1, On::On},
                 Row{"only the head is a backup",
                     R"({"runout": {"chain": [0, 3], "loaded_slot": 2}})", true, 2, 0, On::On},
                 Row{"runout null", R"({"runout": null, "loaded_slot": -1})", true, -1, -1, On::On},
                 Row{"empty chain", R"({"runout": {"chain": [], "loaded_slot": 0}})", true, -1, -1,
                     On::OnWithoutBackup},
                 Row{"swap disabled", R"({"runout_swap_enabled": false})", true, -1, -1, On::Off},
                 Row{"head names no bay", R"({"runout": {"chain": [9], "loaded_slot": 0}})", true,
                     -1, -1, On::On},
                 Row{"head is itself", R"({"runout": {"chain": [0], "loaded_slot": 0}})", true, -1,
                     -1, On::On},
                 Row{"head not a number", R"({"runout": {"chain": ["1"], "loaded_slot": 0}})", true,
                     -1, -1, On::On});
    INFO(row.name);

    helix::test::StartedBackend<CfsRemapHelper> backend;
    backend.fire_status(make_cfs_notification(make_flat_fork_box()));
    json frame = row.whole ? make_flat_fork_box() : json::object();
    frame.update(json::parse(row.patch, nullptr, false));
    REQUIRE_NOTHROW(backend.fire_status(make_cfs_notification(frame)));

    const auto caps = backend.get_endless_spool_capabilities();
    const auto cfg = backend.get_endless_spool_config();
    CHECK(caps.available());
    CHECK(caps.enabled == row.enabled);
    // With no backup to show, this keeps the UI from claiming that no lanes match.
    if (row.enabled == On::OnWithoutBackup) {
        CHECK(caps.backup_loaded_only);
    }
    CHECK(cfg.empty() == (row.slot < 0));
    for (int slot = 0; slot < 4; ++slot) {
        INFO("slot " << slot);
        CHECK(endless_spool_backup_for(cfg, slot) == (slot == row.slot ? row.backup : -1));
    }

    // A stock frame drops the fork-era chain.
    backend.fire_status(make_cfs_notification(make_runout_box(0)));
    CHECK(backend.get_endless_spool_config().empty());
}

TEST_CASE("CFS flat: payload slot indices are the bays across a box gap",
          "[ams][cfs][flat][endless_spool][1464]") {
    const json box = make_gapped_fork_box();
    helix::test::StartedBackend<CfsRemapHelper> backend;
    backend.fire_status(make_cfs_notification(box));

    CHECK(backend.get_system_info().current_slot == 6);
    const auto cfg = backend.get_endless_spool_config();
    CHECK(endless_spool_backup_for(cfg, 6) == 8);
    CHECK(endless_spool_backup_for(cfg, 2) == -1);

    SECTION("the external entry still reads as bypass") {
        json bypass = box;
        bypass["loaded_slot"] = 12;
        bypass["runout"] = nullptr;
        backend.fire_status(make_cfs_notification(bypass));
        CHECK(backend.get_system_info().current_slot == -2);
    }
}

TEST_CASE("CFS fork: commands name the firmware slot, or are refused",
          "[ams][cfs][fork][select_slot][1464]") {
    enum class Act { Load, Change, External, Write, Clear };
    struct Row {
        const char* name;
        int revision;        // 0 = not published
        int mapping_version; // 0 = not published
        bool delta_after;    // a frame without the version fields follows
        Act act;
        int slot;
        const char* sent; // nullptr = refused, nothing sent
    };
    const Row row = GENERATE(
        Row{"load", 0, 0, false, Act::Load, 7, "T7"},
        Row{"swap", 0, 0, false, Act::Change, 8, "T8"},
        Row{"external", 0, 0, false, Act::External, -2, "T12"},
        Row{"revision 2 load", 2, 0, false, Act::Load, 7, "BOX_SELECT_SLOT SLOT=7"},
        Row{"revision 2 swap", 2, 0, false, Act::Change, 8, "BOX_SELECT_SLOT SLOT=8"},
        Row{"revision 2 external", 2, 0, false, Act::External, -2, "BOX_SELECT_SLOT SLOT=12"},
        Row{"print mapping 1", 0, 1, false, Act::Load, 7, "BOX_SELECT_SLOT SLOT=7"},
        Row{"a delta keeps the capability", 2, 0, true, Act::Load, 7, "BOX_SELECT_SLOT SLOT=7"},
        Row{"slot clear", 0, 0, false, Act::Clear, 6, "_BOX_SLOT_CLEAR SLOT=6"},
        Row{"load an unreported bay", 0, 0, false, Act::Load, 2, nullptr},
        Row{"swap to an unreported bay", 0, 0, false, Act::Change, 1, nullptr},
        Row{"clear an unreported bay", 0, 0, false, Act::Clear, 2, nullptr});
    INFO(row.name);

    helix::test::StartedBackend<CfsRemapHelper> backend;
    json box = make_gapped_fork_box();
    if (row.revision) {
        box["api_revision"] = row.revision;
    }
    if (row.mapping_version) {
        box["print_mapping_version"] = row.mapping_version;
    }
    if (row.act == Act::External) {
        box["loaded_slot"] = -1;
        box["runout"] = nullptr;
    }
    backend.fire_status(make_cfs_notification(box));
    if (row.delta_after) {
        backend.fire_status(make_cfs_notification(json{{"temp_c", 25}}));
    }

    if (row.act == Act::Clear) {
        // The box's clear goes out with the cleared edit; Clear Spool on the lane writes
        // nothing to the box.
        if (row.sent) {
            backend.push(row.slot, "", "", "", kAmsDefaultSlotColor);
            CHECK(backend.captured == std::vector<std::string>{row.sent});
        } else {
            static_cast<helix::AmsBackend&>(backend).clear_slot_override(row.slot);
            CHECK(backend.captured.empty());
        }
        return;
    }
    const AmsError err = row.act == Act::Load     ? backend.load_filament(row.slot)
                         : row.act == Act::Change ? backend.change_tool(row.slot)
                                                  : backend.enable_bypass();
    if (!row.sent) {
        CHECK(err.result == AmsResult::INVALID_SLOT);
        CHECK(backend.dispatched.empty());
        if (row.act == Act::Change) {
            CHECK(err.technical_msg == "Slot 1 not known to the box firmware");
        }
        return;
    }
    REQUIRE(err.success());
    CHECK(backend.dispatched == std::vector<std::string>{row.sent});
}

// The fork's box.py registers NOZZLE_CLEAN and BOX_ERROR_CLEAR, and no stock
// error-resume or tag re-read command (redub23/k2-plus-custom-firmware extras/box.py).
TEST_CASE("CFS fork: buttons send only commands the fork registers", "[ams][cfs][fork]") {
    helix::test::StartedBackend<CfsRemapHelper> backend;
    backend.fire_status(make_cfs_notification(make_flat_fork_box()));
    backend.captured.clear();

<<<<<<< HEAD
    SECTION("Reset clears the fork's errors with BOX_ERROR_CLEAR") {
        REQUIRE(backend.reset().success());
        CHECK(backend.captured == std::vector<std::string>{"BOX_ERROR_CLEAR"});
=======
    SECTION("Reset is not offered and sends no stock error clear") {
        CHECK_FALSE(backend.reset_available());
        CHECK(backend.reset().result == AmsResult::NOT_SUPPORTED);
        CHECK(backend.captured.empty());
>>>>>>> upstream/main
    }
    SECTION("Recover resumes through RESUME") {
        REQUIRE(backend.recover().success());
        CHECK(backend.captured == std::vector<std::string>{"RESUME"});
    }
    SECTION("Clean Nozzle sends the fork's NOZZLE_CLEAN") {
        REQUIRE(find_action(backend, "nozzle_clean").has_value());
        REQUIRE(backend.execute_device_action("nozzle_clean", {}).success());
        CHECK(backend.captured == std::vector<std::string>{"NOZZLE_CLEAN"});
    }
    SECTION("Refresh RFID is not offered") {
        CHECK_FALSE(find_action(backend, "refresh_rfid").has_value());
    }
}

namespace {

/// A revision 2 Fork frame whose boxes[] lists @p online per address.
json fork_frame_with_links(const std::vector<std::pair<int, bool>>& online) {
    std::vector<int> addresses;
    json boxes = json::array();
    for (const auto& [address, up] : online) {
        addresses.push_back(address);
        boxes.push_back({{"address", address}, {"online", up}, {"temp_c", up ? json(24) : json()}});
    }
    json box = make_fork_box_with_boxes(addresses);
    box["api_revision"] = 2;
    box["boxes"] = boxes;
    return box;
}

/// The Communication Test's box query, answered by the test.
const helix::test::FakeMoonrakerClient::RpcCall*
comm_test_query(helix::test::FakeMoonrakerClient& client) {
    const helix::test::FakeMoonrakerClient::RpcCall* found = nullptr;
    for (const auto& call : client.rpc_calls) {
        if (call.method == "printer.objects.query" && call.params.contains("objects") &&
            call.params["objects"].contains("box") && call.params["objects"].size() == 1) {
            found = &call;
        }
    }
    return found;
}

} // namespace

TEST_CASE("CFS comm test verdict reads each box's link", "[ams][cfs][fork][comm_test]") {
    json box = fork_frame_with_links({{1, true}, {2, true}});

    SECTION("every box answering passes") {
        const AmsError v = AmsBackendCfs::comm_test_verdict(box);
        CHECK(v.result == AmsResult::SUCCESS);
        CHECK(v.user_msg == "Communication test passed");
    }
    SECTION("a box not answering fails and is named") {
        box["boxes"][1]["online"] = false;
        const AmsError v = AmsBackendCfs::comm_test_verdict(box);
        CHECK(v.result == AmsResult::NOT_CONNECTED);
        CHECK(v.user_msg == "Communication test failed");
        CHECK(v.suggestion.find("CFS Unit 2") != std::string::npos);
        CHECK(v.suggestion.find("CFS Unit 1") == std::string::npos);
    }
    SECTION("no box found on the bus fails") {
        box["boxes"] = json::array();
        CHECK(AmsBackendCfs::comm_test_verdict(box).result == AmsResult::NOT_CONNECTED);
    }
    SECTION("no status to judge by is not a pass") {
        for (const char* flag : {"data_ready", "driver_ready"}) {
            CAPTURE(flag);
            json unready = box;
            unready[flag] = false;
            CHECK(AmsBackendCfs::comm_test_verdict(unready).result == AmsResult::WRONG_STATE);
        }
        json no_boxes = box;
        no_boxes.erase("boxes");
        CHECK(AmsBackendCfs::comm_test_verdict(no_boxes).result == AmsResult::WRONG_STATE);
    }
}

TEST_CASE("CFS comm test is offered only where the firmware reports each box's link",
          "[ams][cfs][fork][comm_test]") {
    enum class Frame { Links, NoBoxes, NoUnitList, Stock };
    const Frame kind = GENERATE(Frame::Links, Frame::NoBoxes, Frame::NoUnitList, Frame::Stock);
    CAPTURE(static_cast<int>(kind));

    helix::test::StartedBackend<CfsRemapHelper> backend;
    if (kind != Frame::Stock) {
        json frame =
            kind == Frame::NoBoxes ? make_flat_fork_box() : fork_frame_with_links({{1, true}});
        if (kind == Frame::NoUnitList) {
            frame.erase("boxes");
        }
        backend.fire_status(make_cfs_notification(frame));
    } else {
        CHECK(find_action(backend, "refresh_rfid").has_value());
    }
    CHECK(find_action(backend, "comm_test").has_value() == (kind == Frame::Links));
}

TEST_CASE("CFS comm test reports the printer's answer", "[ams][cfs][fork][comm_test]") {
    helix::test::StartedBackend<CfsRemapHelper> fork;
    fork.fire_status(make_cfs_notification(fork_frame_with_links({{1, true}, {2, true}})));
    auto& client = fork.wire().fake_client();

    // The settings button, which wants no verdict, asks the printer too.
    REQUIRE(fork.execute_device_action("comm_test", {}).success());
    CHECK(comm_test_query(client) != nullptr);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    std::optional<AmsError> answer;
    REQUIRE(fork.run_device_action("comm_test", {}, [&answer](const AmsError& r) { answer = r; })
                .success());
    const auto* query = comm_test_query(client);
    REQUIRE(query != nullptr);
    // Nothing is reported before the printer answers.
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE_FALSE(answer.has_value());

    SECTION("a fresh reading with a box gone quiet fails, though the last frame said online") {
        json reply = fork_frame_with_links({{1, true}, {2, false}});
        query->success_cb(json{{"result", {{"status", {{"box", reply}}}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
        REQUIRE(answer.has_value());
        CHECK(answer->result == AmsResult::NOT_CONNECTED);
    }
    SECTION("no answer is its own result") {
        MoonrakerError err;
        err.type = MoonrakerErrorType::TIMEOUT;
        err.message = "timed out";
        query->error_cb(err);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        REQUIRE(answer.has_value());
        CHECK(answer->result == AmsResult::TIMEOUT);
        CHECK(answer->user_msg == "No answer from the CFS");
    }
}

TEST_CASE("CFS fork: the print map replaces a pending one and is no tool table write",
          "[ams][cfs][fork][print_map][1464]") {
    CHECK(AmsBackendCfs::print_map_gcode({0, 1, 2}, {{0, 5}}) == "BOX_PRINT_MAP MAP=0:5,1:1,2:2");
    CHECK(AmsBackendCfs::print_map_gcode({}, {{3, 9}, {1, 6}}) == "BOX_PRINT_MAP MAP=1:6,3:9");
    CHECK(AmsBackendCfs::print_map_gcode({0}, {{0, 2}, {3, 1}}) == "BOX_PRINT_MAP MAP=0:2");
    CHECK(AmsBackendCfs::print_map_gcode({}, {}).empty());
    CHECK(AmsBackendCfs::print_map_gcode({0}, {{0, helix::ui::kExternalSpoolSlot}}) ==
          "BOX_PRINT_MAP MAP=0:0");

    helix::test::StartedBackend<CfsRemapHelper> backend;
    json box = make_gapped_fork_box();
    box["api_revision"] = 4;
    backend.fire_status(make_cfs_notification(box));
    CHECK(helix::printer::can_remap(backend));
    CHECK_FALSE(helix::printer::remap_is_persistent(backend.get_remap_strategy()));
    REQUIRE(backend.build_preprint_gcode({0, 1}, {{0, 9}, {1, 10}}) ==
            "BOX_PRINT_MAP MAP=0:9,1:10");
    CHECK(backend.build_preprint_gcode({0, 1}, {}) == "BOX_PRINT_MAP MAP=0:0,1:1");
    CHECK(backend.can_set_tool_mapping(0, 5).result == AmsResult::NOT_SUPPORTED);

    // Without the pre-print send there is no remap at all.
    backend.fire_status(make_cfs_notification(make_flat_fork_box()));
    box["api_revision"] = 1;
    backend.fire_status(make_cfs_notification(box));
    CHECK_FALSE(helix::printer::can_remap(backend));
    CHECK(backend.set_tool_mapping(0, 1).result == AmsResult::NOT_SUPPORTED);
    CHECK(backend.captured.empty());

<<<<<<< HEAD
        SECTION("load") {
            REQUIRE(backend.load_filament(7).result == AmsResult::SUCCESS);
            CHECK(backend.dispatched == std::vector<std::string>{"BOX_SELECT_SLOT SLOT=7"});
        }
        SECTION("swap") {
            REQUIRE(backend.change_tool(8).result == AmsResult::SUCCESS);
            CHECK(backend.dispatched == std::vector<std::string>{"BOX_SELECT_SLOT SLOT=8"});
        }
        SECTION("external spool") {
            box["loaded_slot"] = -1;
            box["runout"] = nullptr;
            backend.fire_status(make_cfs_notification(box));
            REQUIRE(backend.enable_bypass().result == AmsResult::SUCCESS);
            CHECK(backend.dispatched == std::vector<std::string>{"BOX_SELECT_SLOT SLOT=12"});
        }
    }

    SECTION("revision 1 with print_mapping_version 1") {
        box["print_mapping_version"] = 1;
        backend.fire_status(make_cfs_notification(box));
        REQUIRE(backend.load_filament(7).result == AmsResult::SUCCESS);
        CHECK(backend.dispatched == std::vector<std::string>{"BOX_SELECT_SLOT SLOT=7"});
    }

    SECTION("revision 1 without print mapping keeps T<n>") {
        backend.fire_status(make_cfs_notification(box));
        REQUIRE(backend.load_filament(7).result == AmsResult::SUCCESS);
        CHECK(backend.dispatched == std::vector<std::string>{"T7"});
    }

    SECTION("revision 1 without print mapping keeps T<external>") {
        box["loaded_slot"] = -1;
        box["runout"] = nullptr;
        backend.fire_status(make_cfs_notification(box));
        REQUIRE(backend.enable_bypass().result == AmsResult::SUCCESS);
        CHECK(backend.dispatched == std::vector<std::string>{"T12"});
    }

    SECTION("a delta without the version fields keeps the capability") {
        box["api_revision"] = 2;
        backend.fire_status(make_cfs_notification(box));
        backend.fire_status(make_cfs_notification(json{{"temp_c", 25}}));
        REQUIRE(backend.load_filament(7).result == AmsResult::SUCCESS);
        CHECK(backend.dispatched == std::vector<std::string>{"BOX_SELECT_SLOT SLOT=7"});
    }

    SECTION("stock dialect is unchanged") {
        CHECK(AmsBackendCfs::load_gcode(7, CfsMacroVariant::K2).find("BOX_SELECT_SLOT") ==
              std::string::npos);
        CHECK(AmsBackendCfs::swap_gcode(7, CfsMacroVariant::K1).find("BOX_SELECT_SLOT") ==
              std::string::npos);
    }
}

// BOX_PRINT_MAP sets the tool->slot map for the next print only, so the Fork
// remap is a pre-print send. Its MAP= is BOX_PRINT_START's: file tool, then
// global slot, which is our bay index.
TEST_CASE("CFS fork: print mapping goes out as BOX_PRINT_MAP before the print",
          "[ams][cfs][fork][print_map]") {
    helix::test::StartedBackend<CfsRemapHelper> backend;
    json box = make_gapped_fork_box();

    SECTION("revision 4 sends the map") {
        box["api_revision"] = 4;
        backend.fire_status(make_cfs_notification(box));

        CHECK(backend.get_remap_strategy() == AmsBackend::RemapStrategy::PrePrintSend);
        CHECK(backend.requires_preprint_send());
        CHECK(helix::printer::can_remap(backend));
        CHECK_FALSE(helix::printer::remap_is_persistent(backend.get_remap_strategy()));

        CHECK(backend.build_preprint_gcode({0, 1}, {{0, 5}, {1, 6}}) ==
              "BOX_PRINT_MAP MAP=0:5,1:6");

        // The format, apart from which slots this box set can feed.
        CHECK(AmsBackendCfs::print_map_gcode({0, 1}, {{0, 5}, {1, 2}}) ==
              "BOX_PRINT_MAP MAP=0:5,1:2");
        // A used tool the user left alone is still named, at its own slot, so
        // the map says what the whole print means.
        CHECK(AmsBackendCfs::print_map_gcode({0, 1, 2}, {{0, 5}}) ==
              "BOX_PRINT_MAP MAP=0:5,1:1,2:2");
        // Tool order is the file's, not the remap's insertion order.
        CHECK(AmsBackendCfs::print_map_gcode({}, {{3, 9}, {1, 6}}) == "BOX_PRINT_MAP MAP=1:6,3:9");
    }

    SECTION("no remap still sends the identity map for the file's tools") {
        box["api_revision"] = 4;
        backend.fire_status(make_cfs_notification(box));
        CHECK(AmsBackendCfs::print_map_gcode({0, 1}, {}) == "BOX_PRINT_MAP MAP=0:0,1:1");
        CHECK(backend.build_preprint_gcode({0, 1}, {}) == "BOX_PRINT_MAP MAP=0:0,1:1");
        CHECK(backend.build_preprint_gcode({0, 1}, {{0, 0}, {1, 1}}) ==
              "BOX_PRINT_MAP MAP=0:0,1:1");
    }

    SECTION("a start with nothing to map clears any pending map") {
        box["api_revision"] = 4;
        backend.fire_status(make_cfs_notification(box));
        CHECK(AmsBackendCfs::print_map_gcode({}, {}).empty());
        CHECK(backend.build_preprint_gcode({}, {}) == "BOX_PRINT_MAP MAP=");
        CHECK(backend.build_preprint_gcode({}, {{2, 2}}) == "BOX_PRINT_MAP MAP=");
    }

    SECTION("the map names only the file's tools") {
        box["api_revision"] = 4;
        backend.fire_status(make_cfs_notification(box));
        CHECK(AmsBackendCfs::print_map_gcode({0}, {{0, 2}, {3, 1}}) == "BOX_PRINT_MAP MAP=0:2");
        // A tool the file does not use cannot refuse the print either: slot 1
        // sits in a box this chain does not have.
        CHECK(backend.check_preprint_remap({0}, {{0, 9}, {3, 1}}).success());
        CHECK(backend.build_preprint_gcode({0}, {{0, 9}, {3, 1}}) == "BOX_PRINT_MAP MAP=0:9");
    }

    SECTION("an unremapped start after a remapped one overwrites the pending map") {
        box["api_revision"] = 4;
        backend.fire_status(make_cfs_notification(box));
        REQUIRE(backend.build_preprint_gcode({0, 1}, {{0, 9}, {1, 10}}) ==
                "BOX_PRINT_MAP MAP=0:9,1:10");
        CHECK(backend.build_preprint_gcode({0, 1}, {}) == "BOX_PRINT_MAP MAP=0:0,1:1");
    }

    SECTION("a remap to a slot that cannot feed sends only the clear and says why") {
        box["api_revision"] = 4;
        box["boxes"] = json::array(
            {json{{"address", 2}, {"online", false}}, json{{"address", 3}, {"online", true}}});
        backend.fire_status(make_cfs_notification(box));

        // Box 2 (slots 4-7) is not answering.
        auto err = backend.check_preprint_remap({0}, {{0, 5}});
        CHECK(err.result == AmsResult::WRONG_STATE);
        CHECK(err.slot_index == 5);
        CHECK(err.user_msg.find("Disconnected") != std::string::npos);
        CHECK(backend.build_preprint_gcode({0}, {{0, 5}}) == "BOX_PRINT_MAP MAP=");

        // Box 1 (slots 0-3) is not on the bus at all.
        err = backend.check_preprint_remap({0}, {{0, 1}});
        CHECK(err.result == AmsResult::INVALID_SLOT);
        CHECK(err.slot_index == 1);
        CHECK(backend.build_preprint_gcode({0}, {{0, 1}}) == "BOX_PRINT_MAP MAP=");

        // One bad target refuses the whole map, not just its own entry.
        CHECK(backend.build_preprint_gcode({0, 1}, {{0, 9}, {1, 5}}) == "BOX_PRINT_MAP MAP=");

        // Box 3 answers.
        CHECK(backend.check_preprint_remap({0}, {{0, 9}}).success());
        CHECK(backend.build_preprint_gcode({0}, {{0, 9}}) == "BOX_PRINT_MAP MAP=0:9");
    }

    SECTION("the pre-print send is not a BOX_MODIFY_TN table write") {
        box["api_revision"] = 4;
        backend.fire_status(make_cfs_notification(box));
        CHECK(backend.can_set_tool_mapping(0, 5).result == AmsResult::NOT_SUPPORTED);
        CHECK(backend.set_tool_mapping(0, 5).result == AmsResult::NOT_SUPPORTED);
        CHECK(backend.captured.empty());
    }

    SECTION("revision 3 is not trusted with BOX_PRINT_MAP") {
        box["api_revision"] = 3;
        backend.fire_status(make_cfs_notification(box));
        CHECK(backend.get_remap_strategy() == AmsBackend::RemapStrategy::Native);
        CHECK_FALSE(backend.requires_preprint_send());
        CHECK(backend.build_preprint_gcode({0, 1}, {{0, 5}, {1, 6}}).empty());
        CHECK(backend.build_preprint_gcode({}, {}).empty());
    }

    SECTION("revision 2 has no BOX_PRINT_MAP: BOX_SET_ROUTING, no pre-print send") {
        box["api_revision"] = 2;
        backend.fire_status(make_cfs_notification(box));
        CHECK(backend.get_remap_strategy() == AmsBackend::RemapStrategy::Native);
        CHECK_FALSE(backend.requires_preprint_send());
        CHECK(backend.build_preprint_gcode({0, 1}, {{0, 5}, {1, 2}}).empty());
        CHECK(backend.build_preprint_gcode({0, 1}, {}).empty());
        CHECK(backend.build_preprint_gcode({}, {}).empty());
    }

    SECTION("revision 1 has none either") {
        backend.fire_status(make_cfs_notification(box));
        CHECK(backend.get_remap_strategy() == AmsBackend::RemapStrategy::Native);
        CHECK_FALSE(backend.requires_preprint_send());
    }

    SECTION("a box that turns stock drops it") {
        box["api_revision"] = 4;
        backend.fire_status(make_cfs_notification(box));
        REQUIRE(backend.requires_preprint_send());
        backend.fire_status(make_cfs_notification(make_cfs_status_json()["box"]));
        CHECK(backend.get_remap_strategy() == AmsBackend::RemapStrategy::Native);
        CHECK_FALSE(backend.requires_preprint_send());
    }
}

// box.py loads an unmapped T<n> from slot n, so a print reaches the external
// spool only through the map. The firmware numbers that slot past the last bay
// and reports it as the `index` of its `external: true` entry.
TEST_CASE("CFS fork: the print map sends the external spool as the slot the box reports",
          "[ams][cfs][fork][print_map][2295]") {
    constexpr int kExternal = helix::ui::kExternalSpoolSlot;

    SECTION("the format") {
        CHECK(AmsBackendCfs::print_map_gcode({0}, {{0, kExternal}}, 4) == "BOX_PRINT_MAP MAP=0:4");
        CHECK(AmsBackendCfs::print_map_gcode({0, 1}, {{1, kExternal}}, 8) ==
              "BOX_PRINT_MAP MAP=0:0,1:8");
        CHECK(AmsBackendCfs::print_map_gcode({}, {{2, kExternal}}, 4) == "BOX_PRINT_MAP MAP=2:4");
        // No external slot reported: the entry cannot be sent.
        CHECK(AmsBackendCfs::print_map_gcode({0}, {{0, kExternal}}) == "BOX_PRINT_MAP MAP=0:0");
    }

    helix::test::StartedBackend<CfsRemapHelper> backend;

    SECTION("one box: the external spool is slot 4") {
        json box = make_fork_box_with_boxes({1});
        box["api_revision"] = 4;
        backend.fire_status(make_cfs_notification(box));
        CHECK(backend.print_map_reaches_external_spool());
        CHECK(backend.check_preprint_remap({0}, {{0, kExternal}}).success());
        CHECK(backend.build_preprint_gcode({0}, {{0, kExternal}}) == "BOX_PRINT_MAP MAP=0:4");
        CHECK(backend.build_preprint_gcode({0, 1}, {{0, kExternal}, {1, 2}}) ==
              "BOX_PRINT_MAP MAP=0:4,1:2");
    }

    SECTION("two boxes: the external spool is slot 8") {
        json box = make_fork_box_with_boxes({1, 2});
        box["api_revision"] = 4;
        backend.fire_status(make_cfs_notification(box));
        CHECK(backend.print_map_reaches_external_spool());
        CHECK(backend.build_preprint_gcode({0}, {{0, kExternal}}) == "BOX_PRINT_MAP MAP=0:8");
    }

    SECTION("no external entry: the external spool is refused, not sent as a bay") {
        json box = make_flat_fork_box();
        box["api_revision"] = 4;
        backend.fire_status(make_cfs_notification(box));
        REQUIRE(backend.requires_preprint_send());
        CHECK_FALSE(backend.print_map_reaches_external_spool());
        const auto err = backend.check_preprint_remap({0}, {{0, kExternal}});
        CHECK(err.result == AmsResult::INVALID_SLOT);
        CHECK(backend.build_preprint_gcode({0}, {{0, kExternal}}) == "BOX_PRINT_MAP MAP=");
        // Everything else goes out as before.
        CHECK(backend.build_preprint_gcode({0, 1}, {{0, 2}}) == "BOX_PRINT_MAP MAP=0:2,1:1");
    }

    SECTION("revision 3 has no print map to carry it") {
        json box = make_fork_box_with_boxes({1});
        box["api_revision"] = 3;
        backend.fire_status(make_cfs_notification(box));
        CHECK_FALSE(backend.print_map_reaches_external_spool());
        CHECK(backend.build_preprint_gcode({0}, {{0, kExternal}}).empty());
    }

    SECTION("a stock box has none") {
        backend.fire_status(make_cfs_notification(make_cfs_status_json()["box"]));
        CHECK_FALSE(backend.print_map_reaches_external_spool());
        CHECK(backend.build_preprint_gcode({0}, {{0, kExternal}}).empty());
    }
}

TEST_CASE("CFS stock keeps its native remap and no pre-print send", "[ams][cfs][print_map]") {
    CfsRemapHelper backend;
    CHECK(backend.get_remap_strategy() == AmsBackend::RemapStrategy::Native);
    CHECK_FALSE(backend.requires_preprint_send());
    CHECK(backend.build_preprint_gcode({0, 1}, {{0, 5}, {1, 2}}).empty());
    CHECK(backend.build_preprint_gcode({0, 1}, {}).empty());
}

// A bay in a box missing from the chain is refused, not sent: box.py registers
// no T<n> for a slot it has not found.
TEST_CASE("CFS fork: a bay no box reported is refused", "[ams][cfs][fork][1464]") {
    helix::test::StartedBackend<CfsRemapHelper> backend;
    backend.fire_status(make_cfs_notification(make_gapped_fork_box()));

    SECTION("load") {
        const auto err = backend.load_filament(2);
        CHECK(err.result == AmsResult::INVALID_SLOT);
        CHECK(backend.dispatched.empty());
    }

    SECTION("tool change") {
        const auto err = backend.change_tool(1);
        CHECK(err.result == AmsResult::INVALID_SLOT);
        CHECK(err.technical_msg == "Slot 1 not known to the box firmware");
        CHECK(backend.dispatched.empty());
    }

    SECTION("slot clear") {
        helix::AmsBackend& base = backend;
        base.clear_slot_override(2);
        CHECK(backend.captured.empty());
    }
}

// The redub23 box.py has no BOX_MODIFY_TN; its tool table is BOX_SET_ROUTING,
// published back as `tool_routing`. MERGE=1 keeps routes the call does not
// name, because the print-start flow sends one remap per tool.
TEST_CASE("CFS fork: tool remap goes through BOX_SET_ROUTING", "[ams][cfs][fork][remap]") {
    helix::test::StartedBackend<CfsRemapHelper> stock;
    stock.fire_status(make_cfs_notification(make_multi_unit_box(1)));
    CHECK(helix::printer::can_remap(stock));

    helix::test::StartedBackend<CfsRemapHelper> fork;
    fork.fire_status(make_cfs_notification(make_flat_fork_box()));
    CHECK(helix::printer::can_remap(fork));
    REQUIRE(fork.set_tool_mapping(0, 1).result == AmsResult::SUCCESS);
    REQUIRE(fork.captured.size() == 1);
    CHECK(fork.captured[0] == "BOX_SET_ROUTING MERGE=1 T0=1");
}

TEST_CASE("CFS fork: tool_routing drives the published tool map", "[ams][cfs][fork][remap]") {
    helix::test::StartedBackend<CfsRemapHelper> fork;
    json box = make_flat_fork_box();
    box["tool_routing"] = json::object({{"0", 2}});
    fork.fire_status(make_cfs_notification(box));
    {
        const auto mapping = fork.get_tool_mapping();
        REQUIRE(mapping.size() >= 1);
        CHECK(mapping[0] == 2);
    }
    const uint64_t before = fork.firmware_tool_mapping_generation();

    SECTION("a delta carrying only tool_routing updates the map") {
        fork.fire_status(make_cfs_notification(json::object({{"tool_routing", {{"0", 3}}}})));
        const auto mapping = fork.get_tool_mapping();
        REQUIRE(mapping.size() >= 1);
        CHECK(mapping[0] == 3);
        CHECK(fork.firmware_tool_mapping_generation() > before);
    }

    SECTION("the table clearing at print end returns to identity") {
        fork.fire_status(make_cfs_notification(json::object({{"tool_routing", json::object()}})));
        const auto mapping = fork.get_tool_mapping();
        REQUIRE(mapping.size() >= 1);
        CHECK(mapping[0] == 0);
    }
}

TEST_CASE("CFS fork: box.errors raises and clears a CFS error", "[ams][cfs][fork][errors]") {
    helix::test::StartedBackend<CfsRemapHelper> backend;
    backend.fire_status(make_cfs_notification(make_flat_fork_box()));
    REQUIRE(backend.get_system_info().action == AmsAction::IDLE);

    json errors = json::array();
    errors.push_back({{"box", 1},
                      {"code", 10},
                      {"status", "FEED_TIMEOUT"},
                      {"detail", "(FEED_TIMEOUT): Feed timed out."},
                      {"severity", "fatal"}});
    backend.fire_status(make_cfs_notification(json{{"errors", errors}}));

    auto info = backend.get_system_info();
    REQUIRE(info.action == AmsAction::ERROR);
    REQUIRE(info.operation_detail == "CFS 1 (FEED_TIMEOUT): Feed timed out.");
    auto fault = backend.current_error();
    REQUIRE(fault.has_value());
    REQUIRE_FALSE(fault->recovery_actions.empty());
    CHECK(fault->recovery_actions[0].gcode == "BOX_ERROR_CLEAR");

    backend.fire_status(make_cfs_notification(json{{"errors", json::array()}}));
    REQUIRE(backend.get_system_info().action == AmsAction::IDLE);
    REQUIRE(backend.get_system_info().operation_detail.empty());
}

TEST_CASE("CFS fork: describe_fork_errors names each box", "[ams][cfs][fork][errors]") {
    json errors = json::array();
    errors.push_back({{"box", 2}, {"status", "SLOT_EMPTY"}, {"detail", ""}});
    errors.push_back({{"box", nullptr}, {"status", "BUS"}, {"detail", "bus wedged"}});
    REQUIRE(AmsBackendCfs::describe_fork_errors(errors) == "CFS 2 SLOT_EMPTY\nCFS bus bus wedged");
}

// Per-bay state is keyed by the firmware slot, so a box leaving the chain does
// not hand its bays' state to the box behind it, and a box coming back finds
// its own (#1464).
TEST_CASE("CFS fork: per-bay state stays on its physical slot when a box drops",
          "[ams][cfs][fork][1464]") {
    helix::test::StartedBackend<CfsRemapHelper> backend;
    backend.fire_status(make_cfs_notification(make_fork_box_with_boxes({1, 2, 3})));

    SECTION("a Spoolman-linked override survives its box dropping out") {
        helix::ams::FilamentSlotOverride box2a;
        box2a.spool_name = "Box 2 A spool";
        box2a.spoolman_id = 104;
        CfsTestAccess::seed_override(backend, 4, box2a);
        helix::ams::FilamentSlotOverride box3a;
        box3a.spool_name = "Box 3 A spool";
        box3a.spoolman_id = 108;
        CfsTestAccess::seed_override(backend, 8, box3a);

        backend.fire_status(make_cfs_notification(make_fork_box_with_boxes({1, 3})));
        REQUIRE(CfsTestAccess::get_override(backend, 4).has_value());
        CHECK(CfsTestAccess::get_override(backend, 4)->spool_name == "Box 2 A spool");
        REQUIRE(CfsTestAccess::get_override(backend, 8).has_value());
        CHECK(CfsTestAccess::get_override(backend, 8)->spool_name == "Box 3 A spool");

        backend.fire_status(make_cfs_notification(make_fork_box_with_boxes({1, 2, 3})));
        REQUIRE(CfsTestAccess::get_override(backend, 4).has_value());
        CHECK(CfsTestAccess::get_override(backend, 4)->spool_name == "Box 2 A spool");
        CHECK(CfsTestAccess::get_override(backend, 8)->spool_name == "Box 3 A spool");
    }

    SECTION("an unlinked override is not read as a spool swap") {
        helix::ams::FilamentSlotOverride box2a;
        box2a.spool_name = "Box 2 A spool";
        CfsTestAccess::seed_override(backend, 4, box2a);

        backend.fire_status(make_cfs_notification(make_fork_box_with_boxes({1, 3})));
        backend.fire_status(make_cfs_notification(make_fork_box_with_boxes({1, 2, 3})));
        REQUIRE(CfsTestAccess::get_override(backend, 4).has_value());
        CHECK(CfsTestAccess::get_override(backend, 4)->spool_name == "Box 2 A spool");
    }

    SECTION("bays report the firmware's slot numbers and its tools") {
        backend.fire_status(
            make_cfs_notification(make_fork_box_with_boxes({1, 3}, /*loaded_slot=*/9)));
        const auto info = backend.get_system_info();
        CHECK(info.current_slot == 9);
        CHECK(info.current_tool == 9);
        for (int bay : {0, 3, 8, 11}) {
            INFO("bay " << bay);
            CHECK(backend.get_slot_info(bay).color_rgb == 0x101010u * (bay + 1));
            CHECK(backend.get_slot_info(bay).mapped_tool == bay);
        }
        REQUIRE(info.tool_to_slot_map.size() > 8);
        CHECK(info.tool_to_slot_map[8] == 8);
    }

    SECTION("a bay in the gap is refused, not sent") {
        backend.fire_status(make_cfs_notification(make_fork_box_with_boxes({1, 3})));
        CHECK(backend.load_filament(5).result == AmsResult::INVALID_SLOT);
        CHECK(backend.dispatched.empty());
        REQUIRE(backend.load_filament(9).result == AmsResult::SUCCESS);
        CHECK(backend.dispatched == std::vector<std::string>{"T9"});
    }
}

// The RFID fingerprint of each bay is read under the firmware's slot number, so
// a box leaving the head of the chain does not hand the next box's tags to its
// bays, where they would read as a spool swap and clear its overrides (#1464).
TEST_CASE("CFS fork: RFID fingerprints stay on their bays when a box drops",
          "[ams][cfs][fork][1464]") {
    auto run = [](const std::vector<int>& full, const std::vector<int>& dropped) {
        helix::test::StartedBackend<CfsRemapHelper> backend;
        backend.fire_status(make_cfs_notification(make_fork_box_with_boxes(full)));
        for (int bay = 4; bay < 8; ++bay) {
            helix::ams::FilamentSlotOverride kept;
            kept.spool_name = "Box 2 bay " + std::to_string(bay);
            CfsTestAccess::seed_override(backend, bay, kept);
        }
        std::map<int, std::optional<std::string>> baselines;
        for (int bay = 0; bay < 4 * full.back(); ++bay) {
            baselines[bay] = CfsTestAccess::last_rfid_uid(backend, bay);
        }
        REQUIRE(baselines[8].has_value());

        for (const auto& boxes : {dropped, full}) {
            backend.fire_status(make_cfs_notification(make_fork_box_with_boxes(boxes)));
            for (int bay = 4; bay < 8; ++bay) {
                INFO("bay " << bay);
                REQUIRE(CfsTestAccess::get_override(backend, bay).has_value());
                CHECK(CfsTestAccess::get_override(backend, bay)->spool_name ==
                      "Box 2 bay " + std::to_string(bay));
            }
            for (const auto& [bay, uid] : baselines) {
                INFO("bay " << bay);
                CHECK(CfsTestAccess::last_rfid_uid(backend, bay) == uid);
            }
        }
    };

    SECTION("{1,2,3} -> {2,3} -> {1,2,3}") {
        run({1, 2, 3}, {2, 3});
    }
    SECTION("{1,2,3,4} -> {1,3,4} -> {1,2,3,4}") {
        run({1, 2, 3, 4}, {1, 3, 4});
    }
}

// The lane store is keyed by the same index, so what the box last said about a
// bay stays on that bay's lane while its box is gone, and the shared views
// built from it neither show nor offer the missing box's bays as real ones.
TEST_CASE("CFS fork: lane records stay on their bays when a box drops",
          "[ams][cfs][fork][lane][1464]") {
    helix::test::RegisteredWired<CfsRemapHelper> backend;
    backend->fire_status(make_cfs_notification(make_fork_box_with_boxes({1, 2, 3})));
    backend->fire_status(make_cfs_notification(make_fork_box_with_boxes({1, 3})));

    const auto box2a = helix::ams::lane_sources(backend.lane(4));
    REQUIRE(box2a.firmware.has_value());
    CHECK(box2a.firmware->product_name == std::optional<std::string>("Box 2 A"));
    CHECK(box2a.firmware->spoolman_id == std::optional<int>(104));
    const auto box3a = helix::ams::lane_sources(backend.lane(8));
    REQUIRE(box3a.firmware.has_value());
    CHECK(box3a.firmware->product_name == std::optional<std::string>("Box 3 A"));

    SECTION("the missing box's bays are not offered as lanes") {
        const auto slots = helix::AmsState::instance().collect_available_slots();
        CHECK(slots.size() == 8);
        for (const auto& slot : slots) {
            INFO("slot " << slot.slot_index);
            CHECK((slot.slot_index < 4 || slot.slot_index >= 8));
        }
    }

    SECTION("counts shown to the user are the bays that exist") {
        const auto info = backend->get_system_info();
        CHECK(info.total_slots == 12);
        CHECK(info.present_slot_count() == 8);
        CHECK(info.slot_absent(5));
        CHECK_FALSE(info.slot_exists(5));
        CHECK(info.slot_exists(9));
    }
=======
    // A box that turns stock drops the fork's strategy.
    backend.fire_status(make_cfs_notification(make_cfs_status_json()["box"]));
    CHECK(backend.get_remap_strategy() == AmsBackend::RemapStrategy::Native);
    CHECK_FALSE(backend.requires_preprint_send());
>>>>>>> upstream/main
}
