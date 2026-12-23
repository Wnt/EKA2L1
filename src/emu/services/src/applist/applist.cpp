/*
 * Copyright (c) 2018 EKA2L1 Team
 * 
 * This file is part of EKA2L1 project
 * (see bentokun.github.com/EKA2L1).
 * 
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 * 
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 * 
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include <services/applist/applist.h>
#include <services/applist/op.h>
#include <services/fs/fs.h>
#include <services/context.h>
#include <services/fbs/fbs.h>

#include <common/benchmark.h>
#include <common/cvt.h>
#include <common/log.h>
#include <common/path.h>
#include <common/pystr.h>
#include <common/types.h>

#include <common/common.h>
#include <kernel/kernel.h>
#include <mem/mem.h>
#include <loader/rom.h>
#include <loader/rsc.h>
#include <system/epoc.h>
#include <utils/apacmd.h>
#include <utils/bafl.h>
#include <utils/des.h>
#include <vfs/vfs.h>

#include <algorithm>
#include <functional>
#include <utils/err.h>

#include <config/config.h>
#include <cstdlib>

namespace eka2l1 {
    static const std::array<std::u16string, 10> RECOG_MIME_TYPES = {
        u"image/png",
        u"image/jpeg",
        u"image/bmp",
        u"audio/wav",
        u"audio/mpeg",
        u"video/mp4",
        u"text/html",
        u"text/xml",
        u"application/x-shockwave-flash",
        u"application/octet-stream"
    };

    static void serialize_mime_arrays(common::chunkyseri &seri) {
        utils::cardinality card(static_cast<std::uint32_t>(RECOG_MIME_TYPES.size()));
        card.serialize(seri);

        std::uint32_t uid = 0;

        // Make copy
        for (auto mime: RECOG_MIME_TYPES) {
            epoc::absorb_des_string(mime, seri, true);
            seri.absorb(uid);
        }
    } 

    static void populate_icon_sizes(common::chunkyseri &seri, apa_app_registry *reg, memory_system *mem) {
        std::uint32_t size = reg->app_icons.size();
        seri.absorb(size);
        for (const auto &icon : reg->app_icons) {
            // ROM icons (the ROM's own, and disk AIF icons republished for the ROM FBS) have no host bitmap.
            epoc::bitwise_bitmap *bw = icon.bmp_ ? icon.bmp_->bitmap_
                                                 : eka2l1::ptr<epoc::bitwise_bitmap>(icon.bmp_rom_addr_).get(mem);
            std::int32_t w = bw ? bw->header_.size_pixels.x : 0;
            std::int32_t h = bw ? bw->header_.size_pixels.y : 0;
            seri.absorb(w);
            seri.absorb(h);
        }
    }

    const std::string get_app_list_server_name_by_epocver(const epocver ver) {
        if (ver < epocver::epoc81a) {
            return "AppListServer";
        }

        return "!AppListServer";
    }

    static const char16_t *APA_APP_RUNNER = u"apprun.exe";

    // Which of two registrations for the same app uid to keep. An installed copy
    // supersedes the one in ROM, the way it does on a device; otherwise the drive the
    // scan reaches first wins, so the answer does not depend on scan order.
    static bool should_replace_duplicate_registry(const apa_app_registry &replacement, const apa_app_registry &existing) {
        if (replacement.mandatory_info.uid != existing.mandatory_info.uid) {
            return false;
        }

        if ((existing.land_drive == drive_z) != (replacement.land_drive == drive_z)) {
            return existing.land_drive == drive_z;
        }

        return replacement.land_drive < existing.land_drive;
    }

    // load_registry() checks for a registration of the same path before it starts
    // reading, but the read happens outside the lock, so two workers can both get past
    // that check. Repeat it here, where the entry actually goes in, and settle app uids
    // claimed by more than one registration file while we hold the lock.
    static bool commit_registry(std::vector<apa_app_registry> &regs, apa_app_registry &&reg) {
        auto same_path = std::find_if(regs.begin(), regs.end(), [&reg](const apa_app_registry &existing) {
            return (common::compare_ignore_case(existing.rsc_path, reg.rsc_path) == 0);
        });

        if (same_path != regs.end()) {
            if (same_path->last_rsc_modified == reg.last_rsc_modified) {
                return false;
            }

            regs.erase(same_path);
        }

        if (reg.mandatory_info.uid != 0) {
            auto same_uid = std::find_if(regs.begin(), regs.end(), [&reg](const apa_app_registry &existing) {
                return existing.mandatory_info.uid == reg.mandatory_info.uid;
            });

            if (same_uid != regs.end()) {
                if (!should_replace_duplicate_registry(reg, *same_uid)) {
                    return false;
                }

                regs.erase(same_uid);
            }
        }

        regs.push_back(std::move(reg));
        return true;
    }

    applist_server::applist_server(system *sys)
        : service::typical_server(sys, get_app_list_server_name_by_epocver(sys->get_symbian_version_use()))
        , drive_change_handle_(0)
        , fbsserv(nullptr)
        , fsserv(nullptr)
        , loading_thread_pool_(std::thread::hardware_concurrency() <= 0 ? 4 : std::thread::hardware_concurrency()) {
    }

    applist_server::~applist_server() {
        io_system *io = sys->get_io_system();
        io->remove_drive_change_notify(drive_change_handle_);
    }

    bool applist_server::load_registry_oldarch(eka2l1::io_system *io, const std::u16string &path, drive_number land_drive,
        const language ideal_lang) {
        symfile f = io->open_file(path, READ_MODE | BIN_MODE);

        if (!f) {
            return false;
        }

        std::uint64_t last_mof = 0;

        {
            const std::lock_guard<std::mutex> guard(list_access_mut_);

            auto existed = std::find_if(regs.begin(), regs.end(), [=](const apa_app_registry &reg) {
                return (common::compare_ignore_case(reg.rsc_path, path) == 0);
            });

            last_mof = f->last_modify_since_0ad();

            if (existed != regs.end()) {
                if (existed->last_rsc_modified != last_mof) {
                    regs.erase(existed);
                } else {
                    return false;
                }
            }
        }

        eka2l1::ro_file_stream std_rsc_raw(f.get());
        if (!std_rsc_raw.valid()) {
            LOG_ERROR(SERVICE_APPLIST, "Registry file {} is invalid!", common::ucs2_to_utf8(path));
            return false;
        }

        apa_app_registry reg;

        reg.land_drive = land_drive;
        reg.rsc_path = path;
        reg.last_rsc_modified = last_mof;
        reg.mandatory_info.app_path = eka2l1::replace_extension(path, u".app"); // It seems so.

        if (!read_registeration_info_aif(reinterpret_cast<common::ro_stream *>(&std_rsc_raw), reg, land_drive,
                ideal_lang)) {
            return false;
        }

        if (reg.mandatory_info.short_caption.get_length() == 0) {
            // Use the filename of the register file as the caption
            const std::u16string caption_to_use = eka2l1::replace_extension(eka2l1::filename(path, true),
                u"");

            reg.mandatory_info.short_caption.assign(nullptr, caption_to_use);
            reg.mandatory_info.long_caption.assign(nullptr, caption_to_use);
        }

        address romaddr = static_cast<address>(f->seek(0, file_seek_mode::address));

        if (romaddr == 0xFFFFFFFF) {
            romaddr = 0;
        }

        f->seek(0, file_seek_mode::beg);

        {
            // Icon creation modifies kernel and services (creating bitmap)
            // So we use a mutex to safeguard it
            const std::lock_guard<std::mutex> guard(list_access_mut_);

            const bool rom_fbs = epoc::rom_fbs_enabled(kern->get_epoc_version());
            loader::rom *rom_info = rom_fbs ? kern->get_rom_info() : nullptr;

            if (!read_icon_data_aif(reinterpret_cast<common::ro_stream *>(&std_rsc_raw), fbsserv, reg.app_icons,
                                    romaddr, rom_fbs, rom_info ? kern->get_memory_system() : nullptr,
                                    rom_info ? rom_info->header.rom_root_dir_list : 0)) {
                return false;
            }
        }

        std::u16string caption_file_path = eka2l1::replace_extension(path, u"") + u"_caption.rsc";
        caption_file_path = utils::get_nearest_lang_file(io, caption_file_path, ideal_lang, land_drive);

        f = io->open_file(caption_file_path, READ_MODE | BIN_MODE);

        if (f) {
            eka2l1::ro_file_stream caption_file_stream(f.get());
            if (!caption_file_stream.valid()) {
                LOG_INFO(SERVICE_APPLIST, "Caption file for {} is corrupted!", common::ucs2_to_utf8(reg.mandatory_info.short_caption.to_std_string(nullptr)));
            } else {
                if (!read_caption_data_oldarch(reinterpret_cast<common::ro_stream *>(&caption_file_stream), reg)) {
                    LOG_INFO(SERVICE_APPLIST, "Failed to read caption file for {}", common::ucs2_to_utf8(reg.mandatory_info.short_caption.to_std_string(nullptr)));
                }
            }
        }

        if (reg.mandatory_info.short_caption.get_length() == 0) {
            reg.caps.is_hidden = true;
        }

        const std::lock_guard<std::mutex> guard(list_access_mut_);
        return commit_registry(regs, std::move(reg));
    }

    bool applist_server::load_registry(eka2l1::io_system *io, const std::u16string &path, drive_number land_drive,
        const language ideal_lang) {
        // common::benchmarker marker(__FUNCTION__);
        const std::u16string nearest_path = utils::get_nearest_lang_file(io, path, ideal_lang, land_drive);
        symfile f = io->open_file(nearest_path, READ_MODE | BIN_MODE);

        if (!f) {
            return false;
        }

        std::uint64_t last_modified = 0;

        {
            const std::lock_guard<std::mutex> guard(list_access_mut_);

            auto find_result = std::find_if(regs.begin(), regs.end(), [=](const apa_app_registry &reg) {
                return (common::compare_ignore_case(reg.rsc_path, nearest_path) == 0);
            });

            last_modified = f->last_modify_since_0ad();

            if (find_result != regs.end()) {
                if (find_result->last_rsc_modified != last_modified) {
                    regs.erase(find_result);
                } else {
                    return false;
                }
            }
        }

        apa_app_registry reg;

        reg.land_drive = land_drive;
        reg.rsc_path = nearest_path;
        reg.last_rsc_modified = last_modified;

        auto read_rsc_from_file = [](symfile &f, const int id, const bool confirm_sig, std::uint32_t *uid3) -> std::vector<std::uint8_t> {
            eka2l1::ro_file_stream std_rsc_raw(f.get());
            if (!std_rsc_raw.valid()) {
                return {};
            }

            loader::rsc_file std_rsc(reinterpret_cast<common::ro_stream *>(&std_rsc_raw));

            if (confirm_sig) {
                std_rsc.confirm_signature();
            }

            if (uid3) {
                *uid3 = std_rsc.get_uid(3);
            }

            return std_rsc.read(id);
        };

        // Open the file
        auto dat = read_rsc_from_file(f, 1, false, &reg.mandatory_info.uid);

        if (dat.empty()) {
            return false;
        }

        common::ro_buf_stream app_info_resource_stream(&dat[0], dat.size());
        bool result = read_registeration_info(reinterpret_cast<common::ro_stream *>(&app_info_resource_stream),
            reg, land_drive, kern->get_epoc_version() < epocver::epoc95);

        if (!result) {
            return false;
        }

        // Getting our localised resource info
        if (reg.localised_info_rsc_path.empty()) {
            // Assume default path is used
            reg.localised_info_rsc_path.append(1, drive_to_char16(land_drive));
            reg.localised_info_rsc_path += u":\\resource\\apps\\";

            std::u16string name_rsc = eka2l1::replace_extension(eka2l1::filename(reg.rsc_path), u"");

            if (common::lowercase_ucs2_string(name_rsc.substr(name_rsc.length() - 4, 4)) == u"_reg") {
                name_rsc.erase(name_rsc.length() - 4, 4);
            }

            reg.localised_info_rsc_path += name_rsc + u".rsc";
        }

        // Absolute the localised info path
        reg.localised_info_rsc_path = eka2l1::absolute_path(reg.localised_info_rsc_path,
            eka2l1::root_dir(path), true);

        const auto localised_path = utils::get_nearest_lang_file(io, reg.localised_info_rsc_path,
            ideal_lang, land_drive);

        if (localised_path.empty()) {
            return true;
        }

        f = io->open_file(localised_path, READ_MODE | BIN_MODE);

        dat = read_rsc_from_file(f, reg.localised_info_rsc_id, true, nullptr);

        common::ro_buf_stream localised_app_info_resource_stream(&dat[0], dat.size());

        // Read localised info
        // Ignore result
        if (localised_app_info_resource_stream.valid()) {
            read_localised_registration_info(reinterpret_cast<common::ro_stream *>(&localised_app_info_resource_stream),
                reg, land_drive);
        }

        LOG_INFO(SERVICE_APPLIST, "Found app: {}, uid: 0x{:X}",
            common::ucs2_to_utf8(reg.mandatory_info.long_caption.to_std_string(nullptr)),
            reg.mandatory_info.uid);

        if (!eka2l1::is_absolute(reg.icon_file_path, std::u16string(u"c:\\"), true)) {
            // Try to absolute icon path
            // Search the registration file drive, and than the localizable registration file
            std::u16string try_1 = eka2l1::absolute_path(reg.icon_file_path,
                std::u16string(1, drive_to_char16(land_drive)) + u":\\", true);

            if (io->exist(try_1)) {
                reg.icon_file_path = try_1;
            } else {
                try_1[0] = localised_path[0];

                if (io->exist(try_1)) {
                    reg.icon_file_path = try_1;
                } else {
                    reg.icon_file_path = u"";
                }
            }
        }

        const std::lock_guard<std::mutex> guard(list_access_mut_);
        return commit_registry(regs, std::move(reg));
    }

    bool applist_server::delete_registry(const std::u16string &rsc_path) {
        const std::lock_guard<std::mutex> guard(list_access_mut_);

        auto result = std::find_if(regs.begin(), regs.end(), [rsc_path](const apa_app_registry &reg) {
            return common::compare_ignore_case(reg.rsc_path, rsc_path) == 0;
        });

        if (result == regs.end()) {
            return false;
        }

        regs.erase(result);
        return true;
    }

    void applist_server::sort_registry_list() {
        std::sort(regs.begin(), regs.end(), [](const apa_app_registry &lhs, const apa_app_registry &rhs) {
            return lhs.mandatory_info.uid < rhs.mandatory_info.uid;
        });
    }

    void applist_server::remove_registries_on_drive(const drive_number drv) {
        common::erase_elements(regs, [drv](const apa_app_registry &reg) {
            return reg.land_drive == drv;
        });
    }

    static const char *OLDARCH_REG_FILE_EXT = ".aif";
    static const char *NEWARCH_REG_FILE_EXT = ".r??";
    static const char16_t *NEWARCH_REG_FILE_SEARCH_WILDCARD16 = u"*.r??";

    void applist_server::on_drive_change(void *userdata, drive_number drv, drive_action act) {
        io_system *io = reinterpret_cast<io_system *>(userdata);
        std::atomic_bool modified = false;

        switch (act) {
        case drive_action_mount: {
            avail_drives_ |= 1 << (drv - drive_a);
            std::vector<std::u16string> register_file_paths;

            if (kern->is_eka1()) {
                rescan_registries_on_drive_oldarch(io, drv, register_file_paths);
            } else {
                rescan_registries_on_drive_newarch(io, drv, register_file_paths);
            }

            auto load_registry_task = loading_thread_pool_.submit_loop<std::size_t>(0, register_file_paths.size(),
                [this, &register_file_paths, &modified, io, drv](std::size_t idx) {
                    bool entry_modified = false;

                    if (kern->is_eka1()) {
                        entry_modified = load_registry_oldarch(io, register_file_paths[idx], drv, language::en);
                    } else {
                        entry_modified = load_registry(io, register_file_paths[idx], drv, language::en);
                    }

                    if (entry_modified) {
                        modified = true;
                    }
                });

            load_registry_task.wait();
            break;
        }

        case drive_action_unmount:
            avail_drives_ &= ~(1 << (drv - drive_a));
            remove_registries_on_drive(drv);
            modified = true;

            break;

        default:
            break;
        }

        if (modified) {
            sort_registry_list();
        }
    }

    void applist_server::rescan_registries_on_drive_oldarch(eka2l1::io_system *io, const drive_number drv,
        std::vector<std::u16string> &register_file_paths) {
        const std::u16string base_dir = std::u16string(1, drive_to_char16(drv)) + u":\\System\\Apps\\";
        auto reg_dir = io->open_dir(base_dir, {}, io_attrib_include_dir);

        if (reg_dir) {
            while (auto ent = reg_dir->get_next_entry()) {
                if ((ent->type == io_component_type::dir) && (ent->name != ".") && (ent->name != "..")) {
                    const std::u16string aif_reg_file = common::utf8_to_ucs2(eka2l1::add_path(
                        ent->full_path, ent->name + OLDARCH_REG_FILE_EXT, true));

                    register_file_paths.push_back(aif_reg_file);
                }
            }
        }
    }

    void applist_server::rescan_registries_on_drive_newarch(eka2l1::io_system *io, const drive_number drv,
        std::vector<std::u16string> &register_file_paths) {
        const std::u16string import_rsc_path = std::u16string(1, drive_to_char16(drv)) + u":\\Private\\10003a3f\\import\\apps\\" + NEWARCH_REG_FILE_SEARCH_WILDCARD16;
        const std::u16string rom_rscs_path = std::u16string(1, drive_to_char16(drv)) + u":\\Private\\10003a3f\\apps\\" + NEWARCH_REG_FILE_SEARCH_WILDCARD16;

        // Supposedly to only scan in ROM, but it's not really that strict on the emulator ;)
        rescan_registries_on_drive_newarch_with_path(io, drv, rom_rscs_path, register_file_paths);
        rescan_registries_on_drive_newarch_with_path(io, drv, import_rsc_path, register_file_paths);
    }

    void applist_server::rescan_registries_on_drive_newarch_with_path(eka2l1::io_system *io, const drive_number drv, const std::u16string &path,
        std::vector<std::u16string> &results) {
        auto reg_dir = io->open_dir(path, {}, io_attrib_include_file);
        bool modded = false;

        if (reg_dir) {
            while (auto ent = reg_dir->get_next_entry()) {
                if (ent->type == io_component_type::file) {
                    results.push_back(common::utf8_to_ucs2(ent->full_path));
                }
            }
        }
    }

    bool applist_server::rescan_registries(eka2l1::io_system *io) {
        LOG_INFO(SERVICE_APPLIST, "Loading app registries");

        std::atomic_bool global_modified = false;

        if (avail_drives_ == 0) {
            // Stepping one below drive_a would leave the enum's value range.
            for (int drv_index = drive_z; drv_index >= drive_a; drv_index--) {
                const drive_number drv = static_cast<drive_number>(drv_index);
                if (io->get_drive_entry(drv)) {
                    avail_drives_ |= 1 << (drv - drive_a);
                }
            }
        }

        // Delete entries that no longer exist...
        std::size_t prev = regs.size();

        common::erase_elements(regs, [io](const apa_app_registry &reg) {
            return !io->exist(reg.rsc_path);
        });

        if (prev != regs.size()) {
            global_modified = true;
        }

        std::vector<std::u16string> register_file_paths;

        for (std::uint8_t i = 0; i < drive_count; i++) {
            if (avail_drives_ & (1 << i)) {
                drive_number drv = static_cast<drive_number>(static_cast<int>(drive_a) + i);

                if (kern->is_eka1()) {
                    rescan_registries_on_drive_oldarch(io, drv, register_file_paths);
                } else {
                    rescan_registries_on_drive_newarch(io, drv, register_file_paths);
                }
            }
        }

        auto current_lang = kern->get_current_language();

        auto load_registry_task = loading_thread_pool_.submit_loop<std::size_t>(0, register_file_paths.size(),
            [this, &register_file_paths, &global_modified, io, current_lang](std::size_t idx) {
                bool modified = false;

                auto path = register_file_paths[idx];
                drive_number drv = char16_to_drive(path[0]);

                if (kern->is_eka1()) {
                    modified = load_registry_oldarch(io, register_file_paths[idx], drv, current_lang);
                } else {
                    modified = load_registry(io, register_file_paths[idx], drv, current_lang);
                }

                if (modified) {
                    global_modified = true;
                }
            });

        load_registry_task.wait();

        if (global_modified) {
            sort_registry_list();
        }

        // Register drive change callback
        if (!drive_change_handle_) {
            drive_change_handle_ = io->register_drive_change_notify([this](void *userdata, drive_number drv, drive_action act) {
                return on_drive_change(userdata, drv, act);
            }, io);
        }

        LOG_INFO(SERVICE_APPLIST, "Done loading!");
        return global_modified.load();
    }

    int applist_server::legacy_level() {
        if (kern->get_epoc_version() < epocver::epoc7) {
            return APA_LEGACY_LEVEL_OLD;
        } else if (kern->get_epoc_version() < epocver::epoc81a) {
            return APA_LEGACY_LEVEL_S60V2;
        } else if (kern->get_epoc_version() < epocver::eka2) {
            return APA_LEGACY_LEVEL_TRANSITION;
        }

        return APA_LEGACY_LEVEL_MORDEN;
    }

    void applist_server::connect(service::ipc_context &ctx) {
        create_session<applist_session>(&ctx);
        server::connect(ctx);
    }

    void applist_server::init() {
        fbsserv = reinterpret_cast<fbs_server *>(kern->get_by_name<service::server>(
            epoc::get_host_fbs_server_name_by_epocver(kern->get_epoc_version())));

        fsserv = kern->get_by_name<eka2l1::fs_server>(epoc::fs::get_server_name_through_epocver(
            kern->get_epoc_version()));

        rescan_registries(sys->get_io_system());

        flags |= AL_INITED;
    }

    std::vector<apa_app_registry> &applist_server::get_registerations() {
        if (!(flags & AL_INITED)) {
            // Initialize
            init();
        }

        const std::lock_guard<std::mutex> guard(list_access_mut_);
        return regs;
    }

    apa_app_registry *applist_server::get_registration(const std::uint32_t uid) {
        std::unique_lock<std::mutex> guard(list_access_mut_);

        if (!(flags & AL_INITED)) {
            guard.unlock();

            // Initialize
            init();

            guard.lock();
        }

        auto result = std::lower_bound(regs.begin(), regs.end(), uid, [](const apa_app_registry &lhs, const std::uint32_t rhs) {
            return lhs.mandatory_info.uid < rhs;
        });

        if (result != regs.end() && result->mandatory_info.uid == uid) {
            return &(*result);
        }

        return nullptr;
    }

    void applist_server::is_accepted_to_run(service::ipc_context &ctx) {
        auto exe_name = ctx.get_argument_value<std::u16string>(0);

        if (!exe_name) {
            ctx.complete(false);
            return;
        }

        LOG_TRACE(SERVICE_APPLIST, "Asking permission to launch: {}, accepted", common::ucs2_to_utf8(*exe_name));
        ctx.complete(true);
    }

    void applist_server::default_screen_number(service::ipc_context &ctx) {
        const epoc::uid app_uid = *ctx.get_argument_value<epoc::uid>(0);
        apa_app_registry *reg = get_registration(app_uid);

        if (!reg) {
            ctx.complete(epoc::error_not_found);
            return;
        }

        ctx.complete(reg->default_screen_number);
    }

    void applist_server::app_language(service::ipc_context &ctx) {
        // Apparc derives this from the phone language -- "Get application language
        // for current phone language" in aplappinforeader.cpp, which then narrows it
        // to the nearest localised resource file the app actually ships. Answering a
        // constant here pins every app's UI to English whatever the locale says.
        // EKA2L1 has no per-app resource set to narrow against, so the phone language
        // is the whole answer; keep the old reply for the values that are not one
        // (ELangTest and the internal "any").
        language app_lang = kern->get_current_language();
        if ((app_lang < language::en) || (app_lang == language::any)) {
            app_lang = language::en;
        }

        ctx.write_data_to_descriptor_argument<language>(1, app_lang);
        ctx.complete(0);
    }

    void applist_server::app_count(service::ipc_context &ctx) {
        // Apparc answers with the count as the completion code, and leaves control panel
        // items out of the application list.
        std::int32_t count = 0;

        for (const auto &reg : regs) {
            if (!(reg.caps.flags & apa_capability::control_panel_item)) {
                count++;
            }
        }

        ctx.complete(count);
    }

    void applist_server::embed_count(service::ipc_context &ctx) {
        // The count is the completion code; control panel items are left out (APSSES.CPP EmbedCount).
        std::int32_t count = 0;

        for (const auto &reg : regs) {
            if (reg.caps.flags & apa_capability::control_panel_item) {
                continue;
            }

            if ((reg.caps.ability == apa_capability::embeddability::embeddable) || (reg.caps.ability == apa_capability::embeddability::embeddable_only)) {
                count++;
            }
        }

        ctx.complete(count);
    }

    // A translated OPL program (UID1 KDirectFileStoreLayoutUid, UID2 KUidOplApp 0x100055C1, UID3 its app
    // UID; RMRSol, RMRGolf, RMRReverse, Atomic) is an .app that is not a DLL: nothing can load it as code.
    // Returns its UID3 when the file at the path is one, 0 otherwise.
    static std::uint32_t opl_app_uid_at(io_system *io, const std::u16string &app_path) {
        if (app_path.empty()) {
            return 0;
        }
        symfile app_file = io->open_file(app_path, READ_MODE | BIN_MODE);
        if (!app_file) {
            return 0;
        }
        std::uint32_t uids[3] = { 0, 0, 0 };
        const bool whole = (app_file->read_file(0, uids, 4, 3) == 3 * 4);
        app_file->close();
        return (whole && (uids[1] == 0x100055C1)) ? uids[2] : 0;
    }

    // Desk (and any StartApp by command line) names the OPL .app itself; start it the way launch_app() does
    // for a registry launch, through the OPL launcher. Returns false when the path is not an OPL app.
    bool applist_server::launch_opl_app_by_path(const std::u16string &app_path, kernel::uid *thread_id, bool &ok) {
        const std::uint32_t uid = opl_app_uid_at(sys->get_io_system(), app_path);
        if (!uid) {
            return false;
        }
        apa_app_registry *reg = get_registration(uid);
        if (!reg) {
            LOG_ERROR(SERVICE_APPLIST, "StartApp: OPL app {} (0x{:X}) is not registered", common::ucs2_to_utf8(app_path), uid);
            ok = false;
            return true;
        }
        epoc::apa::command_line parameter;
        parameter.launch_cmd_ = epoc::apa::command_run;
        ok = launch_app(*reg, parameter, thread_id);
        LOG_TRACE(SERVICE_APPLIST, "StartApp: OPL app {} (0x{:X}) through the OPL launcher: {}", common::ucs2_to_utf8(app_path),
            uid, ok ? "started" : "failed");
        return true;
    }

    void applist_server::launch_app_s60v2(service::ipc_context &ctx, const bool return_thread_id) {
        std::optional<std::u16string> cmd_line = ctx.get_argument_value<std::u16string>(0);
        if (!cmd_line || cmd_line->empty()) {
            LOG_ERROR(SERVICE_APPLIST, "StartApp: no command line");
            ctx.complete(epoc::error_argument);
            return;
        }

        // FullCommandLine(): "<app path> <command letter><document> <tail>", the path quoted when it has spaces.
        std::u16string app_path;
        const std::u16string &cmd = cmd_line.value();

        if (cmd[0] == u'"') {
            const std::size_t closing = cmd.find(u'"', 1);
            app_path = cmd.substr(1, (closing == std::u16string::npos) ? std::u16string::npos : closing - 1);
        } else {
            app_path = cmd.substr(0, cmd.find(u' '));
        }

        {
            kernel::uid opl_thread_id = 0;
            bool opl_ok = false;
            if (launch_opl_app_by_path(app_path, &opl_thread_id, opl_ok)) {
                if (!opl_ok) {
                    ctx.complete(epoc::error_not_found);
                    return;
                }
                if (return_thread_id) {
                    ctx.write_data_to_descriptor_argument<kernel::uid_eka1>(1, static_cast<kernel::uid_eka1>(opl_thread_id));
                }
                ctx.complete(epoc::error_none);
                return;
            }
        }

        codeseg_ptr seg = kern->get_lib_manager()->load(app_path);
        if (!seg) {
            LOG_ERROR(SERVICE_APPLIST, "StartApp: cannot load {}", common::ucs2_to_utf8(app_path));
            ctx.complete(epoc::error_not_found);
            return;
        }

        std::u16string app_launch = APA_APP_RUNNER;
        if (std::get<0>(seg->get_uids()) == epoc::EXECUTABLE_UID) {
            app_launch = app_path;
        }

        kernel::uid thread_id = 0;
        if (!launch_app(app_launch, cmd, &thread_id, ctx.msg->own_thr->owning_process(), std::get<2>(seg->get_uids()))) {
            LOG_ERROR(SERVICE_APPLIST, "StartApp: failed to create the app process (command line: {})", common::ucs2_to_utf8(cmd));
            ctx.complete(epoc::error_no_memory);
            return;
        }

        LOG_TRACE(SERVICE_APPLIST, "StartApp: {}", common::ucs2_to_utf8(cmd));

        if (return_thread_id) {
            ctx.write_data_to_descriptor_argument<kernel::uid_eka1>(1, static_cast<kernel::uid_eka1>(thread_id));
        }

        ctx.complete(epoc::error_none);
    }

    void applist_server::start_document_by_uid_s60v2(service::ipc_context &ctx, const bool create) {
        std::optional<std::u16string> doc_name = ctx.get_argument_value<std::u16string>(0);
        std::optional<epoc::uid> app_uid = ctx.get_argument_value<epoc::uid>(1);

        if (!doc_name || !app_uid) {
            ctx.complete(epoc::error_argument);
            return;
        }

        apa_app_registry *reg = get_registration(app_uid.value());
        if (!reg) {
            LOG_ERROR(SERVICE_APPLIST, "{}Document: no application 0x{:X}", create ? "Create" : "Start", app_uid.value());
            ctx.complete(epoc::error_not_found);
            return;
        }

        epoc::apa::command_line parameter;
        parameter.launch_cmd_ = create ? epoc::apa::command_create : epoc::apa::command_open;
        parameter.document_name_ = doc_name.value();

        kernel::uid thread_id = 0;
        if (!launch_app(*reg, parameter, &thread_id)) {
            ctx.complete(epoc::error_general);
            return;
        }

        LOG_TRACE(SERVICE_APPLIST, "{}Document: app 0x{:X}, command line {}", create ? "Create" : "Start", app_uid.value(),
            common::ucs2_to_utf8(parameter.to_string(true)));

        ctx.write_data_to_descriptor_argument<kernel::uid_eka1>(2, static_cast<kernel::uid_eka1>(thread_id));
        ctx.complete(epoc::error_none);
    }

    void applist_server::get_app_info(service::ipc_context &ctx) {
        const epoc::uid app_uid = *ctx.get_argument_value<epoc::uid>(0);
        apa_app_registry *reg = get_registration(app_uid);

        if (!reg) {
            ctx.complete(epoc::error_not_found);
            return;
        }
        
        apa_app_info info_copy = reg->mandatory_info;
        auto map_to_host_ite = uids_app_to_executable.find(app_uid);

        if (map_to_host_ite != uids_app_to_executable.end()) {
            info_copy.app_path = std::u16string(MAPPED_EXECUTABLE_HEAD_STRING) + u"_" + map_to_host_ite->second +
                UNIQUE_MAPPED_EXTENSION_STRING;
        }

        // TApaAppInfoBC (7.0) clients get the prefix that fits, as apparc does.
        ctx.write_data_to_descriptor_argument<apa_app_info>(1, info_copy, nullptr, true);
        ctx.complete(epoc::error_none);
    }

    void applist_server::get_app_icon_file_name(service::ipc_context &ctx) {
        const epoc::uid app_uid = *ctx.get_argument_value<epoc::uid>(0);
        apa_app_registry *reg = get_registration(app_uid);

        // Either the registeration doesn't exist, or the icon file doesn't exist
        if (!reg) {
            ctx.complete(epoc::error_not_found);
            return;
        }

        if (reg->icon_file_path.empty()) {
            ctx.complete(epoc::error_not_supported);
            return;
        }

        epoc::filename fname_des(reg->icon_file_path);

        ctx.write_data_to_descriptor_argument<epoc::filename>(1, fname_des);
        ctx.complete(epoc::error_none);
    }

    struct app_icon_handles {
        std::uint32_t bmp_handle;
        std::uint32_t mask_bmp_handle;
    };

    static app_icon_handles icon_pair_handles(apa_app_registry &reg, const std::size_t pair) {
        app_icon_handles handles;
        handles.bmp_handle = reg.app_icons[pair * 2].bmp_rom_addr_ ? reg.app_icons[pair * 2].bmp_rom_addr_
                                                                   : reg.app_icons[pair * 2].bmp_->id;
        handles.mask_bmp_handle = reg.app_icons[pair * 2 + 1].bmp_rom_addr_ ? reg.app_icons[pair * 2 + 1].bmp_rom_addr_
                                                                             : reg.app_icons[pair * 2 + 1].bmp_->id;
        return handles;
    }

    std::size_t applist_icon_pair_for_int_request(const std::size_t pair_count, const std::int32_t request,
        const std::function<std::size_t(std::int32_t)> &by_side) {
        // Symbian 7.0s EAppListServAppIconByUid (16): RApaLsSession::GetAppIcon(TUid, TInt, CApaMaskedBitmap&).
        // Its server answers CApaAppData::Icon(TInt) - an index into the AIF's icon list (the Series 80 file
        // dialogs ask for icon 0 of every application). Later releases read the TInt as a side in pixels; a
        // value past the icon list is taken that way, so neither reading ever misses.
        if ((request >= 0) && (static_cast<std::size_t>(request) < pair_count)) {
            return static_cast<std::size_t>(request);
        }

        return by_side(request);
    }

    // Symbian 7.0s op 16 (EAppListServAppIconByUid): arg0 = app UID, arg1 = icon index (or side in pixels),
    // arg2 = TPckg<SReturnData_AppIconByUid> { TInt iIcon; TInt iIconMask; } - the two FBS handles.
    // It used to fall to the unimplemented default (KErrNotSupported), and Documents' File > Save as, whose
    // file-name dialog walks the app list for its document-type icons, left with that error: the "System /
    // Unknown error" note instead of the dialog.
    void applist_server::get_app_icon_by_uid(service::ipc_context &ctx) {
        std::optional<epoc::uid> app_uid = ctx.get_argument_value<epoc::uid>(0);
        std::optional<std::int32_t> request = ctx.get_argument_value<std::int32_t>(1);

        if (!app_uid || !request) {
            ctx.complete(epoc::error_argument);
            return;
        }

        apa_app_registry *reg = get_registration(app_uid.value());

        if (!reg || (reg->app_icons.size() < 2)) {
            // CApaAppListServSession::AppIconByUidL: no such app, or an app without an icon: KErrNotFound.
            ctx.complete(epoc::error_not_found);
            return;
        }

        const std::size_t pair = applist_icon_pair_for_int_request(reg->app_icons.size() / 2, request.value(),
            [&](const std::int32_t side) { return pick_icon_pair_by_size(*reg, eka2l1::vec2(side, side)); });

        if (epoc::rom_fbs_enabled(kern->get_epoc_version())
            && (!reg->app_icons[pair * 2].bmp_rom_addr_ || !reg->app_icons[pair * 2 + 1].bmp_rom_addr_)) {
            // Disk-format icons still need an ARM FBS IPC bridge.
            ctx.complete(epoc::error_not_found);
            return;
        }
        const app_icon_handles handle_result = icon_pair_handles(*reg, pair);
        LOG_TRACE(SERVICE_APPLIST, "AppIconByUid 0x{:X} asked {}: pair {} of {}", app_uid.value(), request.value(), pair,
            reg->app_icons.size() / 2);

        ctx.write_data_to_descriptor_argument<app_icon_handles>(2, handle_result);
        ctx.complete(epoc::error_none);
    }

    void applist_server::get_app_icon(service::ipc_context &ctx) {
        std::optional<epoc::uid> app_uid = ctx.get_argument_value<epoc::uid>(0);
        std::optional<std::int32_t> icon_size_width = std::nullopt;
        std::optional<std::int32_t> icon_size_height = std::nullopt;

        if (legacy_level() == APA_LEGACY_LEVEL_OLD) {
            std::optional<eka2l1::vec2> size_vec = ctx.get_argument_data_from_descriptor<eka2l1::vec2>(1);
            if (size_vec.has_value()) {
                icon_size_width = size_vec->x;
                icon_size_height = size_vec->y;
            }
        } else {
            icon_size_width = ctx.get_argument_value<std::int32_t>(1);
            icon_size_height = ctx.get_argument_value<std::int32_t>(2);
        }

        if (!app_uid || !icon_size_width || !icon_size_height) {
            ctx.complete(epoc::error_argument);
            return;
        }

        apa_app_registry *reg = get_registration(app_uid.value());

        if (!reg) {
            ctx.complete(epoc::error_not_found);
            return;
        }

        if (reg->app_icons.size() == 0) {
            // Usually it must have 1
            ctx.complete(epoc::error_not_supported);
            return;
        }

        // An AIF carries its icon in several sizes (the Nokia 9300's: 20x25 list icons, 64x50 Desk icons);
        // CApaAppData::Icon(TSize) answers the one asked for. Take the exact size, else the largest that
        // fits inside it, else the one closest in area.
        const std::size_t pair = pick_icon_pair_by_size(*reg, eka2l1::vec2(icon_size_width.value(), icon_size_height.value()));
        {
            std::optional<apa_app_masked_icon_bitmap> chosen = get_icon(*reg, pair);
            LOG_TRACE(SERVICE_APPLIST, "AppIcon 0x{:X} asked {}x{}: pair {} of {} ({}x{})", app_uid.value(), icon_size_width.value(),
                icon_size_height.value(), pair, reg->app_icons.size() / 2, chosen ? chosen->first->header_.size_pixels.x : -1,
                chosen ? chosen->first->header_.size_pixels.y : -1);
        }

        if (epoc::rom_fbs_enabled(kern->get_epoc_version())
            && (!reg->app_icons[pair * 2].bmp_rom_addr_ || !reg->app_icons[pair * 2 + 1].bmp_rom_addr_)) {
            // Disk-format icons still need an ARM FBS IPC bridge.
            ctx.complete(epoc::error_not_found);
            return;
        }
        const app_icon_handles handle_result = icon_pair_handles(*reg, pair);

        if (legacy_level() == APA_LEGACY_LEVEL_OLD) {
            ctx.write_data_to_descriptor_argument<std::uint32_t>(2, handle_result.bmp_handle);
            ctx.write_data_to_descriptor_argument<std::uint32_t>(3, handle_result.mask_bmp_handle);
        } else {
            ctx.write_data_to_descriptor_argument<app_icon_handles>(3, handle_result);
        }

        ctx.complete(epoc::error_none);
    }

    void applist_server::get_app_icon_sizes(service::ipc_context &ctx) {
        std::optional<epoc::uid> app_uid = ctx.get_argument_value<epoc::uid>(0);

        if (!app_uid) {
            ctx.complete(epoc::error_argument);
            return;
        }

        apa_app_registry *reg = get_registration(app_uid.value());

        if (!reg) {
            ctx.complete(epoc::error_not_found);
            return;
        }

        if (reg->app_icons.size() == 0) {
            ctx.complete(epoc::error_not_supported);
            return;
        }

        std::vector<std::uint8_t> buf;
        common::chunkyseri seri(nullptr, 0, common::SERI_MODE_MEASURE);
        populate_icon_sizes(seri, reg, sys->get_memory_system());

        buf.resize(seri.size());
        seri = common::chunkyseri(buf.data(), buf.size(), common::SERI_MODE_WRITE);
        populate_icon_sizes(seri, reg, sys->get_memory_system());

        ctx.write_data_to_descriptor_argument(2, buf.data(), static_cast<std::uint32_t>(buf.size()));
        ctx.complete(epoc::error_none);
    }

    void applist_server::launch_app(service::ipc_context &ctx) {
        std::optional<std::u16string> cmd_line = ctx.get_argument_value<std::u16string>(0);
        if (!cmd_line) {
            LOG_ERROR(SERVICE_APPLIST, "Failed to launch a new app! Command line is not available.");
            ctx.complete(epoc::error_argument);

            return;
        }

        common::pystr16 cmd_line_py(cmd_line.value());
        auto arguments = cmd_line_py.split();

        if (arguments.empty()) {
            ctx.complete(epoc::error_argument);
            return;
        }

        kernel::uid thread_id = 0;
        bool opl_ok = false;
        if (launch_opl_app_by_path(arguments[0].std_str(), &thread_id, opl_ok)) {
            if (!opl_ok) {
                ctx.complete(epoc::error_not_found);
                return;
            }
        } else {
            // Simply load only
            codeseg_ptr seg = kern->get_lib_manager()->load(arguments[0].std_str());
            if (!seg) {
                LOG_ERROR(SERVICE_APPLIST, "Failed to launch a new app! Cannot load {}", common::ucs2_to_utf8(arguments[0].std_str()));
                ctx.complete(epoc::error_not_found);
                return;
            }
            std::u16string app_launch = APA_APP_RUNNER;

            if (std::get<0>(seg->get_uids()) == epoc::EXECUTABLE_UID) {
                app_launch = arguments[0].std_str();
            }

            if (!launch_app(app_launch, cmd_line.value(), &thread_id, ctx.msg->own_thr->owning_process())) {
                LOG_ERROR(SERVICE_APPLIST, "Failed to create new app process (command line: {})", common::ucs2_to_utf8(cmd_line.value()));
                ctx.complete(epoc::error_no_memory);

                return;
            }
        }

        if (kern->is_eka1()) {
            ctx.write_data_to_descriptor_argument<kernel::uid_eka1>(1, static_cast<kernel::uid_eka1>(thread_id));
        } else {
            ctx.write_data_to_descriptor_argument<kernel::uid>(1, thread_id);
        }

        ctx.complete(epoc::error_none);
    }

    void applist_server::is_program(service::ipc_context &ctx) {
        std::optional<std::u16string> path = ctx.get_argument_value<std::u16string>(0);

        if (!path.has_value()) {
            ctx.complete(epoc::error_argument);
            return;
        }

        hle::lib_manager *lmngr = kern->get_lib_manager();
        std::int32_t is_program = false;

        if (lmngr->load(path.value())) {
            is_program = true;
        }

        ctx.write_data_to_descriptor_argument<std::int32_t>(1, is_program);
        ctx.complete(epoc::error_none);
    }

    void applist_server::get_native_executable_name_if_non_native(service::ipc_context &ctx) {
        std::optional<std::u16string> path = ctx.get_argument_value<std::u16string>(1);

        if (!path.has_value()) {
            ctx.complete(epoc::error_argument);
            return;
        }

        if ((path->find(MAPPED_EXECUTABLE_HEAD_STRING) == 0) && (path->find(UNIQUE_MAPPED_EXTENSION_STRING) != std::u16string::npos)) {
            ctx.write_arg(0, kernel::BRIDAGED_EXECUTABLE_NAME);
            ctx.complete(epoc::error_none);

            return;
        }

        hle::lib_manager *lmngr = kern->get_lib_manager();

        if (!lmngr->load(path.value())) {
            LOG_TRACE(SERVICE_APPLIST, "The file requested is non-native! Stubbed");
        }

        ctx.set_descriptor_argument_length(0, 0);

        LOG_TRACE(SERVICE_APPLIST, "No opaque data is written (stubbed).");
        ctx.complete(0);
    }

    void applist_server::app_info_provided_by_reg_file(service::ipc_context &ctx) {
        std::optional<epoc::uid> app_uid = ctx.get_argument_value<epoc::uid>(0);
        if (!app_uid.has_value()) {
            ctx.complete(epoc::error_argument);
            return;
        }

        apa_app_registry *reg = get_registration(app_uid.value());
        if (!reg) {
            ctx.complete(epoc::error_not_found);
            return;
        }

        const bool reg_file_available = !reg->rsc_path.empty();

        ctx.write_data_to_descriptor_argument(1, reg_file_available);
        ctx.complete(epoc::error_none);
    }

    void applist_server::open_document_with(service::ipc_context &ctx, const std::u16string &path, const epoc::uid app_uid,
        const char *op_name) {
        apa_app_registry *reg = get_registration(app_uid);
        if (!reg) {
            LOG_ERROR(SERVICE_APPLIST, "{}: no application 0x{:X} for {}", op_name, app_uid, common::ucs2_to_utf8(path));
            ctx.complete(epoc::error_not_found);
            return;
        }

        epoc::apa::command_line parameter;
        parameter.launch_cmd_ = epoc::apa::command_open;
        parameter.document_name_ = path;

        kernel::uid thread_id = 0;
        if (!launch_app(*reg, parameter, &thread_id)) {
            LOG_ERROR(SERVICE_APPLIST, "{}: cannot start application 0x{:X} for {}", op_name, app_uid, common::ucs2_to_utf8(path));
            ctx.complete(epoc::error_general);
            return;
        }

        LOG_TRACE(SERVICE_APPLIST, "{}: app 0x{:X}, command line {}", op_name, app_uid,
            common::ucs2_to_utf8(parameter.to_string(true)));

        ctx.write_data_to_descriptor_argument<kernel::uid_eka1>(2, static_cast<kernel::uid_eka1>(thread_id));
        ctx.complete(epoc::error_none);
    }

    void applist_server::start_document_s60v2(service::ipc_context &ctx) {
        std::optional<std::u16string> path = ctx.get_argument_value<std::u16string>(0);
        if (!path || path->empty()) {
            ctx.complete(epoc::error_argument);
            return;
        }

        std::string mime;
        epoc::uid type_uid = 0;
        const epoc::uid app_uid = app_for_document(path.value(), mime, type_uid);

        LOG_INFO(SERVICE_APPLIST, "StartDocument {}: {} -> 0x{:X}", common::ucs2_to_utf8(path.value()), mime, app_uid);

        if (!app_uid) {
            // AppArc leaves with KErrNotFound when no application handles the document's type.
            ctx.complete(epoc::error_not_found);
            return;
        }

        open_document_with(ctx, path.value(), app_uid, "StartDocument");
    }

    void applist_server::start_document_by_data_type_s60v2(service::ipc_context &ctx) {
        std::optional<std::u16string> path = ctx.get_argument_value<std::u16string>(0);
        std::optional<applist_data_type> type = ctx.get_argument_data_from_descriptor<applist_data_type>(1);
        if (!path || path->empty() || !type || (type->data_type.get_length() > sizeof(type->data_type.data))) {
            ctx.complete(epoc::error_argument);
            return;
        }

        const std::string mime(type->data_type.data, type->data_type.get_length());
        const epoc::uid app_uid = app_for_data_type(mime, 0);

        LOG_INFO(SERVICE_APPLIST, "StartDocument {} as {} -> 0x{:X}", common::ucs2_to_utf8(path.value()), mime, app_uid);

        if (!app_uid) {
            ctx.complete(epoc::error_not_found);
            return;
        }

        open_document_with(ctx, path.value(), app_uid, "StartDocumentByDataType");
    }

    void applist_server::recognize_data_s60v2(service::ipc_context &ctx) {
        const std::optional<std::u16string> name = ctx.get_argument_value<std::u16string>(0);
        std::uint8_t *data = ctx.get_descriptor_argument_ptr(1);
        const std::size_t data_size = ctx.get_argument_data_size(1);

        if (!data && data_size != 0) {
            ctx.complete(epoc::error_argument);
            return;
        }

        std::uint8_t empty_data = 0;
        common::ro_buf_stream stream(data ? data : &empty_data, data_size);
        const data_recog_result result = recognize_data_impl(stream, name.value_or(std::u16string()));

        ctx.write_data_to_descriptor_argument<data_recog_result>(2, result);
        ctx.complete(epoc::error_none);
    }

    void applist_server::recognize_specific_data_s60v2(service::ipc_context &ctx) {
        const std::optional<std::u16string> name = ctx.get_argument_value<std::u16string>(0);
        std::uint8_t *data = ctx.get_descriptor_argument_ptr(1);
        const std::size_t data_size = ctx.get_argument_data_size(1);
        std::optional<applist_data_type> type = ctx.get_argument_data_from_descriptor<applist_data_type>(2);

        if ((!data && data_size != 0) || !type || (type->data_type.get_length() > sizeof(type->data_type.data))) {
            ctx.complete(epoc::error_argument);
            return;
        }

        std::uint8_t empty_data = 0;
        common::ro_buf_stream stream(data ? data : &empty_data, data_size);
        data_recog_result result = recognize_data_impl(stream, name.value_or(std::u16string()));

        const std::string wanted(type->data_type.data, type->data_type.get_length());
        const std::string got = result.type_.type_name_.to_std_string(nullptr);

        ctx.complete(((common::compare_ignore_case(wanted.c_str(), got.c_str()) == 0) && (result.confidence_rating_ >= accepted_confidence_)) ? 1 : 0);
    }

    void applist_server::get_app_for_data_type_s60v2(service::ipc_context &ctx) {
        std::optional<applist_data_type> type = ctx.get_argument_data_from_descriptor<applist_data_type>(0);
        if (!type || (type->data_type.get_length() > sizeof(type->data_type.data))) {
            ctx.complete(epoc::error_argument);
            return;
        }

        const std::string mime(type->data_type.data, type->data_type.get_length());
        ctx.complete(static_cast<int>(app_for_data_type(mime, 0)));
    }

    void applist_server::get_preferred_buf_size(service::ipc_context &ctx) {
        LOG_TRACE(SERVICE_APPLIST, "AppList::GetPreferredBufSize stubbed to 0");

        std::uint32_t buf_size = 0;
        ctx.complete(buf_size);
    }

    static bool matches_data_type(const std::string &text, const std::string &pattern) {
        std::size_t position = 0, token = 0, star = std::string::npos, retry = 0;
        while (position < text.size()) {
            if (token < pattern.size() && pattern[token] != '*'
                && (pattern[token] == '?' || pattern[token] == text[position])) {
                ++position;
                ++token;
            } else if (token < pattern.size() && pattern[token] == '*') {
                star = token++;
                retry = position;
            } else if (star != std::string::npos) {
                token = star + 1;
                position = ++retry;
            } else {
                return false;
            }
        }
        while (token < pattern.size() && pattern[token] == '*') {
            ++token;
        }
        return token == pattern.size();
    }

    // KDirectFileStoreLayoutUid or KPermanentFileStoreLayoutUid, then KUidAppDllDoc8 or KUidAppDllDoc16
    // (Documents, Sheet, Presentations and Desk notes on the 9300 write 0x10000037, 0x10003A12, <app>).
    static std::uint32_t native_document_app_uid(const std::uint32_t uids[3]) {
        if ((uids[0] != 0x10000037) && (uids[0] != 0x10000050)) {
            return 0;
        }
        if ((uids[1] != 0x1000006D) && (uids[1] != 0x10003A12)) {
            return 0;
        }
        return uids[2];
    }

    static const char NATIVE_DOCUMENT_TYPE_PREFIX[] = "x-epoc/x-app";

    static std::string native_document_data_type(const std::uint32_t app_uid) {
        return std::string(NATIVE_DOCUMENT_TYPE_PREFIX) + std::to_string(app_uid);
    }

    static std::string lowered(std::string text) {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        return text;
    }

    epoc::uid find_data_type_handler(const std::vector<apa_app_registry> &registries,
        const std::string &mime_type_any_case, epoc::uid native_uid) {
        // TDataType compares folded: rversit.mdl says "text/X-vCalendar", the viewer "text/x-vcalendar".
        const std::string mime_type = lowered(mime_type_any_case);
        epoc::uid result = 0;
        std::int32_t highest_priority = -32768;
        for (const auto &registry : registries) {
            for (const auto &type : registry.data_types) {
                std::int32_t priority = type.priority_;
                const std::string handled = lowered(type.type_);
                if (handled != mime_type) {
                    if (!matches_data_type(mime_type, handled) && !matches_data_type(handled, mime_type)) {
                        continue;
                    }
                    // AppArc lowers wildcard matches by one, except system-priority handlers.
                    if (priority != 0xFFF9) {
                        priority = static_cast<std::int16_t>(static_cast<std::uint32_t>(priority) - 1);
                    }
                }
                if (priority > highest_priority) {
                    highest_priority = priority;
                    result = registry.mandatory_info.uid;
                }
                break;
            }
        }
        return result ? result : native_uid;
    }

    void applist_server::get_app_for_data_type(service::ipc_context &ctx) {
        if (ctx.get_argument_data_size(0) != sizeof(applist_data_type)) {
            ctx.complete(epoc::error_argument);
            return;
        }
        const auto type = ctx.get_argument_data_from_descriptor<applist_data_type>(0);
        if (!type || type->data_type.get_length() > sizeof(type->data_type.data)) {
            ctx.complete(epoc::error_argument);
            return;
        }
        const std::string mime_type(type->data_type.data, type->data_type.get_length());
        const epoc::uid uid = app_for_data_type(mime_type, type->uid);
        ctx.complete(ctx.write_data_to_descriptor_argument(1, uid) ? epoc::error_none : epoc::error_argument);
    }

    epoc::uid applist_server::app_for_data_type(const std::string &mime_type, const epoc::uid native_uid) {
        // TDataType(TUid): the native type names its own application, when that application is here.
        if (mime_type.compare(0, sizeof(NATIVE_DOCUMENT_TYPE_PREFIX) - 1, NATIVE_DOCUMENT_TYPE_PREFIX) == 0) {
            const std::uint32_t app_uid = static_cast<std::uint32_t>(
                std::strtoul(mime_type.c_str() + sizeof(NATIVE_DOCUMENT_TYPE_PREFIX) - 1, nullptr, 10));
            if (app_uid && get_registration(app_uid)) {
                return app_uid;
            }
        }
        return find_data_type_handler(regs, mime_type, native_uid);
    }

    epoc::uid applist_server::app_for_document(const std::u16string &path, std::string &mime, epoc::uid &type_uid) {
        mime.clear();
        type_uid = 0;

        symfile f = nullptr;
        if (!recognize_url(path).empty()) {
            // A link, not a file (a Desk web shortcut): AppArc still asks the recognisers, by the name.
            mime = recognize_url(path);
        } else if ((f = sys->get_io_system()->open_file(path, READ_MODE | BIN_MODE))) {
            ro_file_stream stream(f.get());
            data_recog_result recog = recognize_data_impl(stream, path);
            mime = recog.type_.type_name_.to_std_string(nullptr);
            type_uid = recog.type_.uid_;
            f->close();
        } else {
            const std::u16string ext = eka2l1::path_extension(path);
            mime = ext.empty() ? std::string() : recognize_by_extension(ext);
        }

        return mime.empty() ? 0 : app_for_data_type(mime, 0);
    }

    void applist_server::get_app_for_document_impl(service::ipc_context &ctx, const std::u16string &path, const int result_arg) {
        applist_app_for_document app;
        app.uid = 0;
        app.data_type.uid = 0;

        config::state *conf = kern->get_config();

        if (conf && conf->mime_detection) {
            // Recognise the document as AppForDocumentL does: a native document by its UIDs, anything
            // else by its first bytes, then its name. Series 80's Images, Music player and RealPlayer
            // list a folder by asking this for every file and keep only the ones whose MIME type they
            // handle; an extension echoed back as the type ("JPG") matched nothing, so they listed none.
            std::string mime;
            epoc::uid type_uid = 0;
            app.uid = app_for_document(path, mime, type_uid);

            if (!mime.empty()) {
                app.data_type.data_type.assign(nullptr, mime);
                app.data_type.uid = type_uid;
            }

            LOG_TRACE(SERVICE_APPLIST, "AppList::AppForDocument {}: {} -> 0x{:X}", common::ucs2_to_utf8(path), mime, app.uid);
        } else {
            LOG_TRACE(SERVICE_APPLIST, "AppList::AppForDocument datatype left empty!");
        }

        ctx.write_data_to_descriptor_argument<applist_app_for_document>(result_arg, app);
        ctx.complete(epoc::error_none);
    }

    void applist_server::get_app_for_document_s60v2(service::ipc_context &ctx) {
        std::optional<std::u16string> path = ctx.get_argument_value<std::u16string>(0);
        if (!path.has_value()) {
            ctx.complete(epoc::error_argument);
            return;
        }

        get_app_for_document_impl(ctx, path.value(), 1);
    }

    void applist_server::get_app_for_document_by_file_handle(service::ipc_context &ctx) {
        session_ptr fs_target_session = ctx.sys->get_kernel_system()->get<service::session>(*(ctx.get_argument_value<std::int32_t>(2)));
        const std::uint32_t fs_file_handle = *(ctx.get_argument_value<std::uint32_t>(3));
        file *source_file = fsserv->get_file(fs_target_session->unique_id(), fs_file_handle);

        if (!source_file) {
            ctx.complete(epoc::error_argument);
            return;
        }

        get_app_for_document_impl(ctx, source_file->file_name());
    }

    void applist_server::get_app_for_document(service::ipc_context &ctx) {
        std::optional<std::u16string> path = ctx.get_argument_value<std::u16string>(2);
        if (!path.has_value()) {
            ctx.complete(epoc::error_argument);
            return;
        }

        get_app_for_document_impl(ctx, path.value());
    }

    // weburlrec.mdl and msgurlrec.mdl: the scheme of a URL given as the document's name decides its type,
    // whatever the data; the browser and the message editors register for these types in their AIFs.
    std::string applist_server::recognize_url(const std::u16string &name) {
        static const std::pair<const char16_t *, const char *> schemes[] = {
            { u"http", "X-Epoc-Url/http" }, { u"https", "X-Epoc-Url/https" },
            { u"mailto", "X-Epoc-Url/mailto" }, { u"fax", "X-Epoc-Url/fax" }, { u"sms", "X-Epoc-Url/sms" },
        };

        const std::size_t colon = name.find(u':');
        if (colon != std::u16string::npos) {
            const std::u16string scheme = name.substr(0, colon);
            for (const auto &[known, type] : schemes) {
                if (common::compare_ignore_case(scheme, std::u16string(known)) == 0) {
                    return type;
                }
            }
        }

        return std::string();
    }

    // The media types the Series 80 ROM's own apps and recognisers name (strings in the RAE-6 ROM).
    std::string applist_server::recognize_by_extension(const std::u16string &extension) {
        static const std::pair<const char16_t *, const char *> table[] = {
            { u".jpg", "image/jpeg" }, { u".jpeg", "image/jpeg" }, { u".jpe", "image/jpeg" },
            { u".png", "image/png" }, { u".gif", "image/gif" }, { u".bmp", "image/bmp" },
            { u".tif", "image/tiff" }, { u".tiff", "image/tiff" }, { u".wbmp", "image/vnd.wap.wbmp" },
            { u".mbm", "image/x-epoc-mbm" },
            { u".mp3", "audio/mpeg" }, { u".aac", "audio/aac" }, { u".m4a", "audio/mp4" },
            { u".amr", "audio/amr" }, { u".wav", "audio/wav" }, { u".mid", "audio/midi" },
            { u".midi", "audio/midi" }, { u".rmi", "audio/midi" },
            { u".3gp", "video/3gpp" }, { u".3g2", "video/3gpp2" }, { u".mp4", "video/mp4" },
            { u".rm", "application/vnd.rn-realmedia" }, { u".rv", "video/vnd.rn-realvideo" },
            { u".ra", "audio/x-pn-realaudio" }, { u".ram", "audio/x-pn-realaudio" },
            // The office and organiser formats, named as the ROM's own recognisers name them
            // (recoffice.mdl, rversit.mdl, rectxt.mdl): Sheet's Excel import converter
            // (xl97reader.cnf) takes "application/msexcel" only, not "application/vnd.ms-excel".
            { u".txt", "text/plain" }, { u".doc", "application/msword" },
            { u".xls", "application/msexcel" }, { u".ppt", "application/vnd.ms-powerpoint" },
            { u".pps", "application/vnd.ms-powerpoint" },
            { u".vcs", "text/X-vCalendar" }, { u".ics", "text/X-vCalendar" }, { u".vcf", "text/X-vCard" },
            { u".sis", "application/vnd.symbian.install" }, { u".jar", "application/java-archive" },
            { u".jad", "text/vnd.sun.j2me.app-descriptor" },
        };

        for (const auto &[ext, type] : table) {
            if (common::compare_ignore_case(extension, std::u16string(ext)) == 0) {
                return type;
            }
        }

        return std::string();
    }

    data_recog_result applist_server::recognize_data_impl(common::ro_stream &stream, const std::u16string &name) {
        data_recog_result result{};

        if (const std::string url_type = recognize_url(name); !url_type.empty()) {
            result.type_.type_name_.assign(nullptr, url_type);
            result.confidence_rating_ = data_recognition_confidence_certain;
            return result;
        }

        const std::u16string extension = eka2l1::path_extension(name);

        // Match the S60 web recognizer. It identifies XHTML as text/html; it
        // does not advertise a separate application/xhtml+xml data type.
        if ((common::compare_ignore_case(extension, u".html") == 0)
            || (common::compare_ignore_case(extension, u".htm") == 0)
            || (common::compare_ignore_case(extension, u".shtml") == 0)
            || (common::compare_ignore_case(extension, u".shtm") == 0)
            || (common::compare_ignore_case(extension, u".xhtml") == 0)) {
            result.type_.type_name_.assign(nullptr, "text/html");
            result.confidence_rating_ = data_recognition_confidence_probable;
            return result;
        }

        if (common::compare_ignore_case(extension, u".xml") == 0) {
            result.type_.type_name_.assign(nullptr, "text/xml");
            result.confidence_rating_ = data_recognition_confidence_probable;
            return result;
        }

        std::uint8_t magic4[4] = { 0, 0, 0, 0 };

        stream.seek(0, common::seek_where::beg);
        stream.read(magic4, 4);

        if ((common::compare_ignore_case(extension, u".swf") == 0)
            || (((magic4[0] == 'F') || (magic4[0] == 'C') || (magic4[0] == 'Z'))
                && (magic4[1] == 'W') && (magic4[2] == 'S'))) {
            result.type_.type_name_.assign(nullptr, "application/x-shockwave-flash");
            result.confidence_rating_ = data_recognition_confidence_probable;
            return result;
        }

        // MP3
        if ((magic4[0] == 0xFF) && ((magic4[1] == 0xFB) || (magic4[1] == 0xF3) || (magic4[1] == 0xF2))) {
            result.type_.type_name_.assign(nullptr, "audio/mpeg");
            result.confidence_rating_ = data_recognition_confidence_probable;
            return result;
        }

        // MP3 ver2
        if ((magic4[0] == 0x49) && (magic4[1] == 0x44) && (magic4[2] == 0x33)) {
            result.type_.type_name_.assign(nullptr, "audio/mpeg");
            result.confidence_rating_ = data_recognition_confidence_probable;
            return result;
        }

        std::uint8_t magic8[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
        stream.read(magic8, 8);

        {
            std::uint32_t uids[3] = { 0, 0, 0 };
            std::memcpy(&uids[0], magic4, 4);
            std::memcpy(&uids[1], magic8, 8);

            // A native Symbian document (Documents, Sheet, Presentations, a Desk note): a file store whose
            // UID2 is KUidAppDllDoc names its application in UID3. AppArc types it TDataType(TUid), which
            // is "x-epoc/x-app<decimal UID>" with the UID itself in iUid.
            if (const std::uint32_t app_uid = native_document_app_uid(uids)) {
                result.type_.type_name_.assign(nullptr, native_document_data_type(app_uid));
                result.type_.uid_ = app_uid;
                result.confidence_rating_ = data_recognition_confidence_certain;
                return result;
            }

            // A multi-bitmap file (KMultiBitmapFileImageUid 0x10000042 in a direct file store).
            if ((uids[0] == 0x10000037) && (uids[1] == 0x10000042)) {
                result.type_.type_name_.assign(nullptr, "image/x-epoc-mbm");
                result.confidence_rating_ = data_recognition_confidence_certain;
                return result;
            }
        }

        // RIFF size occupies bytes 4-7, followed by the WAVE form type.
        if ((memcmp(magic4, "RIFF", 4) == 0) && (memcmp(magic8 + 4, "WAVE", 4) == 0)) {
            result.type_.type_name_.assign(nullptr, "audio/wav");
            result.confidence_rating_ = data_recognition_confidence_certain;
            return result;
        }

        // ISO media: "ftyp" at byte 4, then the major brand.
        if (memcmp(magic8, "ftyp", 4) == 0) {
            const char *brand = reinterpret_cast<const char *>(magic8 + 4);
            const char *type = "video/mp4";

            if (memcmp(brand, "3gp", 3) == 0 || memcmp(brand, "3gs", 3) == 0 || memcmp(brand, "3ge", 3) == 0) {
                type = "video/3gpp";
            } else if (memcmp(brand, "3g2", 3) == 0) {
                type = "video/3gpp2";
            } else if (memcmp(brand, "M4A ", 4) == 0) {
                type = "audio/mp4";
            }

            result.type_.type_name_.assign(nullptr, type);
            result.confidence_rating_ = data_recognition_confidence_probable;
            return result;
        }

        const char *magic_type = nullptr;

        if ((magic4[0] == 0xFF) && (magic4[1] == 0xD8) && (magic4[2] == 0xFF)) {
            magic_type = "image/jpeg";
        } else if ((magic4[0] == 0x89) && (magic4[1] == 'P') && (magic4[2] == 'N') && (magic4[3] == 'G')) {
            magic_type = "image/png";
        } else if (memcmp(magic4, "GIF8", 4) == 0) {
            magic_type = "image/gif";
        } else if ((memcmp(magic4, "II*", 3) == 0 && magic4[3] == 0) || (magic4[0] == 'M' && magic4[1] == 'M' && magic4[2] == 0 && magic4[3] == '*')) {
            magic_type = "image/tiff";
        } else if (memcmp(magic4, "MThd", 4) == 0) {
            magic_type = "audio/midi";
        } else if ((memcmp(magic4, "#!AM", 4) == 0) && (memcmp(magic8, "R", 1) == 0)) {
            magic_type = "audio/amr";
        } else if ((memcmp(magic4, ".RMF", 4) == 0)) {
            magic_type = "application/vnd.rn-realmedia";
        } else if ((memcmp(magic4, ".ra", 3) == 0) && (magic4[3] == 0xFD)) {
            magic_type = "audio/x-pn-realaudio";
        } else if ((magic4[0] == 0xFF) && ((magic4[1] & 0xF6) == 0xF0)) {
            // ADTS: MPEG sync with layer bits 00.
            magic_type = "audio/aac";
        } else if ((magic4[0] == 0xFF) && ((magic4[1] & 0xE0) == 0xE0) && ((magic4[1] & 0x06) != 0)) {
            magic_type = "audio/mpeg";
        } else if ((magic4[0] == 'B') && (magic4[1] == 'M')) {
            magic_type = "image/bmp";
        }

        if (magic_type) {
            result.type_.type_name_.assign(nullptr, magic_type);
            result.confidence_rating_ = data_recognition_confidence_probable;
            return result;
        }

        if (!extension.empty()) {
            const std::string by_name = recognize_by_extension(extension);

            if (!by_name.empty()) {
                result.type_.type_name_.assign(nullptr, by_name);
                result.confidence_rating_ = data_recognition_confidence_possible + 1;
                return result;
            }
        }

        // Plain text, as the ROM's text recogniser finds it: the first bytes hold no control
        // characters beyond tab, CR, LF and form feed (bytes from 0x80 on are Latin-1 or UTF-8).
        {
            std::uint8_t head[256];
            stream.seek(0, common::seek_where::beg);
            const std::uint64_t got = stream.read(head, sizeof(head));

            if (got > 0) {
                bool text = true;
                for (std::uint64_t i = 0; i < got; i++) {
                    const std::uint8_t c = head[i];
                    if ((c < 0x20) && (c != '\t') && (c != '\r') && (c != '\n') && (c != 0x0C)) {
                        text = false;
                        break;
                    }
                }

                if (text) {
                    result.type_.type_name_.assign(nullptr, "text/plain");
                    result.confidence_rating_ = data_recognition_confidence_possible + 1;
                    return result;
                }
            }
        }

        // Probable, not possible: EPossible is numerically zero, which a client reads
        // as "nothing recognised this" and answers by taking another path entirely.
        result.type_.type_name_.assign(nullptr, "application/octet-stream");
        result.confidence_rating_ = data_recognition_confidence_probable;
        return result;
    }

    void applist_server::recognize_data(service::ipc_context &ctx) {
        std::uint8_t *data = ctx.get_descriptor_argument_ptr(2);
        const std::size_t data_size = ctx.get_argument_data_size(2);
        const std::optional<std::u16string> name = ctx.get_argument_value<std::u16string>(1);

        if (!data && data_size != 0) {
            ctx.complete(epoc::error_argument);
            return;
        }

        std::uint8_t empty_data = 0;
        common::ro_buf_stream stream(data ? data : &empty_data, data_size);
        const data_recog_result result = recognize_data_impl(stream, name.value_or(std::u16string()));

        ctx.write_data_to_descriptor_argument<data_recog_result>(0, result);
        ctx.complete(epoc::error_none);
    }

    void applist_server::recognize_data_by_file_handle(service::ipc_context &ctx) {
        session_ptr fs_target_session = ctx.sys->get_kernel_system()->get<service::session>(*(ctx.get_argument_value<std::int32_t>(1)));
        const std::uint32_t fs_file_handle = *(ctx.get_argument_value<std::uint32_t>(2));
        file *source_file = fsserv->get_file(fs_target_session->unique_id(), fs_file_handle);

        if (!source_file) {
            ctx.complete(epoc::error_argument);
            return;
        }

        const std::uint64_t current_pos = source_file->tell();
        ro_file_stream stream_read(source_file);

        const data_recog_result result = recognize_data_impl(stream_read, source_file->file_name());
        source_file->seek(current_pos, file_seek_mode::beg);

        if (result.type_.type_name_.get_length() == 0) {
            LOG_WARN(SERVICE_APPLIST, "File MIME data is not recognizable (filename: {})!", common::ucs2_to_utf8(source_file->file_name()));
            ctx.complete(epoc::error_not_supported);
            return;
        }

        ctx.write_data_to_descriptor_argument<data_recog_result>(0, result);
        ctx.complete(epoc::error_none);
    }

    void applist_server::get_supported_data_types_phase1(service::ipc_context &ctx) {
        common::chunkyseri seri(nullptr, 0, common::SERI_MODE_MEASURE);
        serialize_mime_arrays(seri);

        ctx.complete(static_cast<int>(seri.size()));
    }

    void applist_server::get_supported_data_types_phase2(service::ipc_context &ctx) {
        std::uint8_t *data_ptr = ctx.get_descriptor_argument_ptr(0);
        std::size_t data_max_size = ctx.get_argument_max_data_size(0);

        if (!data_ptr || !data_max_size) {
            ctx.complete(epoc::error_argument);
            return;
        }

        common::chunkyseri seri(nullptr, data_max_size, common::SERI_MODE_MEASURE);
        serialize_mime_arrays(seri);

        if (seri.size() > data_max_size) {
            ctx.complete(epoc::error_overflow);
            return;
        }

        seri = common::chunkyseri(data_ptr, data_max_size, common::SERI_MODE_WRITE);
        serialize_mime_arrays(seri);

        ctx.set_descriptor_argument_length(0, static_cast<std::uint32_t>(seri.size()));
        ctx.complete(epoc::error_none);
    }

    void applist_server::get_capability(service::ipc_context &ctx) {
        const epoc::uid app_uid = *ctx.get_argument_value<epoc::uid>(1);
        apa_app_registry *reg = get_registration(app_uid);

        if (!reg) {
            ctx.complete(epoc::error_not_found);
            return;
        }

        ctx.write_data_to_descriptor_argument<apa_capability>(0, reg->caps, nullptr, true);
        ctx.complete(epoc::error_none);
    }

    void applist_server::get_app_executable_name_given_app_uid(service::ipc_context &ctx) {
        std::optional<epoc::uid> app_uid = ctx.get_argument_value<epoc::uid>(2);

        if (!app_uid.has_value()) {
            ctx.complete(epoc::error_argument);
            return;
        }

        auto executable_map_result = uids_app_to_executable.find(app_uid.value());
        if (executable_map_result != uids_app_to_executable.end()) {
            ctx.write_arg(0, kernel::BRIDAGED_EXECUTABLE_NAME);
            ctx.write_arg(1, executable_map_result->second);

            // Return value is opaque data length. Nothing like that at the moment
            ctx.complete(0);
            
            return;
        }

        apa_app_registry *reg = get_registration(app_uid.value());

        if (!reg) {
            ctx.complete(epoc::error_not_found);
            return;
        }

        // Return value is opaque data length. Nothing like that at the moment
        ctx.write_arg(0, reg->mandatory_info.app_path.to_std_string(nullptr));
        ctx.complete(0);
    }

    applist_session::applist_session(service::typical_server *svr, kernel::uid client_ss_uid, epoc::version client_ver)
        : typical_session(svr, client_ss_uid, client_ver)
        , current_index_(0)
        , flags_mask_(0)
        , flags_match_value_(0)
        , requested_screen_mode_(0)
        , embeddability_mask_(0)
        , filter_method_(APP_FILTER_NONE) {
    }

    void applist_session::get_filtered_apps_by_flags(service::ipc_context &ctx) {
        std::optional<std::uint32_t> screen_mode = ctx.get_argument_value<std::uint32_t>(0);
        std::optional<std::uint32_t> flags_mask = ctx.get_argument_value<std::uint32_t>(1);
        std::optional<std::uint32_t> flags_value = ctx.get_argument_value<std::uint32_t>(2);
    
        if (!screen_mode.has_value() || !flags_mask.has_value() || !flags_value.has_value()) {
            ctx.complete(epoc::error_argument);
            return;
        }

        filter_method_ = APP_FILTER_BY_FLAGS;
        flags_mask_ = flags_mask.value();
        flags_match_value_ = flags_value.value();
        requested_screen_mode_ = screen_mode.value();
        current_index_ = 0;

        ctx.complete(epoc::error_none);
    }

    void applist_session::get_next_app(service::ipc_context &ctx) {
        if (filter_method_ == APP_FILTER_NONE) {
            ctx.complete(epoc::error_not_ready);
            return;
        }

        auto &registries = server<applist_server>()->regs;
        for (; current_index_ < registries.size(); current_index_++) {
            if (!registries[current_index_].supports_screen_mode(requested_screen_mode_)) {
                continue;
            }

            if (!matches_current_filter(registries[current_index_])) {
                continue;
            }

            // A 7.0 client may pass TApaAppInfoBC (no iShortCaption); apparc writes the prefix that fits.
            ctx.write_data_to_descriptor_argument<apa_app_info>(1, registries[current_index_].mandatory_info, nullptr, true);
            ctx.complete(epoc::error_none);

            current_index_++;
            return;
        }

        // The client maps KErrNotFound to RApaLsSession::ENoMoreAppsInList.
        ctx.complete(epoc::error_not_found);
    }

    bool applist_session::matches_current_filter(apa_app_registry &reg) {
        switch (filter_method_) {
        case APP_FILTER_ALL:
            return true;

        case APP_FILTER_BY_FLAGS:
            return (reg.caps.flags & flags_mask_) == flags_match_value_;

        case APP_FILTER_BY_EMBED: {
            if (reg.caps.flags & apa_capability::control_panel_item) {
                return false;
            }

            const std::uint32_t ability = static_cast<std::uint32_t>(reg.caps.ability);
            return (ability < 32) && (embeddability_mask_ & (1u << ability));
        }

        default:
            break;
        }

        return false;
    }

    void applist_session::init_app_list_s60v2(service::ipc_context &ctx, const app_filter_method method, const std::uint32_t embed_mask) {
        // TIpcArgs(aScreenMode[, &TPckgC<TApaEmbeddabilityFilter>]); the list is rebuilt from the start.
        requested_screen_mode_ = ctx.get_argument_value<std::uint32_t>(0).value_or(0);
        filter_method_ = method;
        embeddability_mask_ = embed_mask;
        current_index_ = 0;

        ctx.complete(epoc::error_none);
    }

    void applist_session::fetch_s60v2(service::ipc_context *ctx) {
        applist_server *serv = server<applist_server>();

        switch (ctx->msg->function) {
        case applist_request_s60v2_init_full_list:
            init_app_list_s60v2(*ctx, APP_FILTER_ALL, 0);
            break;

        case applist_request_s60v2_init_embed_list:
            // TApaAppCapability::EEmbeddable and EEmbeddableOnly
            init_app_list_s60v2(*ctx, APP_FILTER_BY_EMBED, (1u << static_cast<std::uint32_t>(apa_capability::embeddability::embeddable)) | (1u << static_cast<std::uint32_t>(apa_capability::embeddability::embeddable_only)));
            break;

        case applist_request_s60v2_init_filtered_embed_list: {
            // TApaEmbeddabilityFilter is a single TUint of (1 << TEmbeddability) bits.
            std::optional<std::uint32_t> filter = ctx->get_argument_data_from_descriptor<std::uint32_t>(1);
            init_app_list_s60v2(*ctx, APP_FILTER_BY_EMBED, filter.value_or(0));
            break;
        }

        case applist_request_s60v2_get_next_app:
            get_next_app(*ctx);
            break;

        case applist_request_s60v2_embed_count:
            serv->embed_count(*ctx);
            break;

        case applist_request_s60v2_app_count:
            serv->app_count(*ctx);
            break;

        case applist_request_s60v2_app_info:
            serv->get_app_info(*ctx);
            break;

        case applist_request_s60v2_get_app_capability:
            serv->get_capability(*ctx);
            break;

        case applist_request_s60v2_start_app_without_returning_thread_id:
            serv->launch_app_s60v2(*ctx, false);
            break;

        case applist_request_s60v2_start_app_returning_thread_id:
            serv->launch_app_s60v2(*ctx, true);
            break;

        case applist_request_s60v2_start_document_by_uid:
            serv->start_document_by_uid_s60v2(*ctx, false);
            break;

        case applist_request_s60v2_create_document_by_uid:
            serv->start_document_by_uid_s60v2(*ctx, true);
            break;

        case applist_request_s60v2_app_for_document:
            serv->get_app_for_document_s60v2(*ctx);
            break;

        case applist_request_s60v2_recognize_data:
            serv->recognize_data_s60v2(*ctx);
            break;

        case applist_request_s60v2_recognize_specific_data:
            serv->recognize_specific_data_s60v2(*ctx);
            break;

        case applist_request_s60v2_app_for_data_type:
            serv->get_app_for_data_type_s60v2(*ctx);
            break;

        case applist_request_s60v2_start_document:
            serv->start_document_s60v2(*ctx);
            break;

        case applist_request_s60v2_start_document_by_data_type:
            serv->start_document_by_data_type_s60v2(*ctx);
            break;

        case applist_request_s60v2_get_confidence:
            // TIpcArgs(&TPckg<TInt>)
            ctx->write_data_to_descriptor_argument<std::int32_t>(0, serv->accepted_confidence_);
            ctx->complete(epoc::error_none);
            break;

        case applist_request_s60v2_set_accepted_confidence:
            serv->accepted_confidence_ = ctx->get_argument_value<std::int32_t>(0).value_or(0);
            ctx->complete(epoc::error_none);
            break;

        case applist_request_s60v2_get_buf_size:
            // The size is the completion code.
            ctx->complete(serv->max_data_buf_size_);
            break;

        case applist_request_s60v2_set_buf_size:
            serv->max_data_buf_size_ = ctx->get_argument_value<std::int32_t>(0).value_or(serv->max_data_buf_size_);
            ctx->complete(epoc::error_none);
            break;

        case applist_request_s60v2_is_program:
            serv->is_program(*ctx);
            break;

        case applist_request_s60v2_get_data_types_phase1:
            serv->get_supported_data_types_phase1(*ctx);
            break;

        case applist_request_s60v2_get_data_types_phase2:
            serv->get_supported_data_types_phase2(*ctx);
            break;

        case applist_request_s60v2_set_notify:
            // CApaAppListNotifier re-arms this after every completion: complete it only on a change.
            if (list_change_notify_) {
                list_change_notify_->complete(epoc::error_cancel);
            }

            list_change_notify_ = ctx->move_to_new();
            break;

        case applist_request_s60v2_cancel_notify:
            if (list_change_notify_) {
                list_change_notify_->complete(epoc::error_cancel);
                list_change_notify_.reset();
            }

            ctx->complete(epoc::error_none);
            break;

        case applist_request_s60v2_close_server:
            ctx->complete(epoc::error_none);
            break;

        case applist_request_s60v2_app_icon_by_uid_and_size:
            serv->get_app_icon(*ctx);
            break;

        case applist_request_s60v2_app_icon_by_uid:
            serv->get_app_icon_by_uid(*ctx);
            break;

        case applist_request_s60v2_get_app_icon_sizes:
            serv->get_app_icon_sizes(*ctx);
            break;

        default:
            // A synchronous request that is never completed parks the client thread for good (the
            // Series 80 Desk did exactly that on GetAllApps). Answer the rest with KErrNotSupported.
            LOG_ERROR(SERVICE_APPLIST, "Unimplemented applist opcode {} (Symbian 7.0s table)", ctx->msg->function);
            ctx->complete(epoc::error_not_supported);
            break;
        }
    }

    void applist_session::fetch(service::ipc_context *ctx) {
        const int llevel = server<applist_server>()->legacy_level();
        if (llevel == APA_LEGACY_LEVEL_OLD) {
            switch (ctx->msg->function) {
            case applist_request_oldarch_app_info:
                server<applist_server>()->get_app_info(*ctx);
                break;

            case applist_request_oldarch_start_app:
                server<applist_server>()->launch_app(*ctx);
                break;

            case applist_request_oldarch_is_program:
                server<applist_server>()->is_program(*ctx);
                break;

            case applist_request_oldarch_app_icon_by_uid_and_size:
                server<applist_server>()->get_app_icon(*ctx);
                break;

            case applist_request_oldarch_get_app_icon_sizes:
                server<applist_server>()->get_app_icon_sizes(*ctx);
                break;

            default:
                LOG_ERROR(SERVICE_APPLIST, "Unimplemented applist opcode {}", ctx->msg->function);
                break;
            }
        } else if (llevel == APA_LEGACY_LEVEL_S60V2) {
            fetch_s60v2(ctx);
        } else if (llevel == APA_LEGACY_LEVEL_TRANSITION) {
            switch (ctx->msg->function) {
            case applist_request_trans_app_info:
                server<applist_server>()->get_app_info(*ctx);
                break;

            case applist_request_trans_app_capability:
                server<applist_server>()->get_capability(*ctx);
                break;

            case applist_request_trans_app_icon_filename:
                server<applist_server>()->get_app_icon_file_name(*ctx);
                break;

            case applist_request_trans_app_info_provide_by_reg_file:
                server<applist_server>()->app_info_provided_by_reg_file(*ctx);
                break;

            case applist_request_trans_app_icon_by_uid_and_size:
                server<applist_server>()->get_app_icon(*ctx);
                break;

            case applist_request_trans_start_app_without_returning_thread_id:
                server<applist_server>()->launch_app(*ctx);
                break;

            default:
                LOG_ERROR(SERVICE_APPLIST, "Unimplemented applist opcode 0x{:X}", ctx->msg->function);
                break;
            }
        } else {
            switch (ctx->msg->function) {
            case applist_request_get_default_screen_number:
                server<applist_server>()->default_screen_number(*ctx);
                break;

            case applist_request_app_language:
                server<applist_server>()->app_language(*ctx);
                break;

            case applist_request_app_count:
                server<applist_server>()->app_count(*ctx);
                break;

            case applist_request_rule_based_launching:
                server<applist_server>()->is_accepted_to_run(*ctx);
                break;

            case applist_request_app_info:
                server<applist_server>()->get_app_info(*ctx);
                break;

            case applist_request_app_capability:
                server<applist_server>()->get_capability(*ctx);
                break;

            case applist_request_app_icon_filename:
                server<applist_server>()->get_app_icon_file_name(*ctx);
                break;

            case applist_request_get_executable_name_if_non_native:
                server<applist_server>()->get_native_executable_name_if_non_native(*ctx);
                break;

            case applist_request_app_info_provide_by_reg_file:
                server<applist_server>()->app_info_provided_by_reg_file(*ctx);
                break;

            case applist_request_app_icon_by_uid_and_size:
                server<applist_server>()->get_app_icon(*ctx);
                break;

            case applist_request_preferred_buf_size:
                server<applist_server>()->get_preferred_buf_size(*ctx);
                break;

            case applist_request_app_for_document:
                server<applist_server>()->get_app_for_document(*ctx);
                break;

            case applist_request_app_for_data_type:
                server<applist_server>()->get_app_for_data_type(*ctx);
                break;

            case applist_request_app_for_document_passed_by_file_handle:
                server<applist_server>()->get_app_for_document_by_file_handle(*ctx);
                break;

            case applist_request_recognize_data:
                server<applist_server>()->recognize_data(*ctx);
                break;

            case applist_request_recognize_data_passed_by_file_handle:
                server<applist_server>()->recognize_data_by_file_handle(*ctx);
                break;

            case applist_request_get_executable_name_given_app_uid:
                server<applist_server>()->get_app_executable_name_given_app_uid(*ctx);
                break;

            case applist_request_get_data_types_phase1:
                server<applist_server>()->get_supported_data_types_phase1(*ctx);
                break;
                
            case applist_request_get_data_types_phase2:
                server<applist_server>()->get_supported_data_types_phase2(*ctx);
                break;

            case applsit_request_init_attr_filtered_list:
                get_filtered_apps_by_flags(*ctx);
                break;

            case applist_request_get_next_app:
                get_next_app(*ctx);
                break;

            // Registries are scanned before any guest process runs, so the first scan is
            // always complete already and the observer is satisfied as it registers.
            case applist_request_register_list_population_complete_observer:
            case applist_request_cancel_list_population_complete_observer:
                ctx->complete(epoc::error_none);
                break;

            default:
                LOG_ERROR(SERVICE_APPLIST, "Unimplemented applist opcode 0x{:X}", ctx->msg->function);
                break;
            }
        }
    }

    bool apa_app_registry::supports_screen_mode(const int mode_num) {
        if (mode_num < 0) {
            return true;
        }

        if (view_datas.size() == 0) {
            return (mode_num == 0);
        }

        for (std::size_t i = 0; i < view_datas.size(); i++) {
            if (view_datas[i].screen_mode_ == mode_num) {
                return true;
            }
        }

        return false;
    }

    void apa_app_registry::get_launch_parameter(std::u16string &native_executable_path, epoc::apa::command_line &args) {
        const std::u16string app_path = mandatory_info.app_path.to_std_string(nullptr);

        if (caps.flags & apa_capability::built_as_dll) {
            native_executable_path = APA_APP_RUNNER;
        } else {
            native_executable_path = mandatory_info.app_path.to_std_string(nullptr);
        }

        // A launch without a document gets the application's name as its document (the old-arch
        // command line always names one); a caller that names a document (a file, a URL for the S80
        // browser, Start/CreateDocument) keeps it.
        if (args.document_name_.empty()) {
            args.document_name_ = eka2l1::replace_extension(eka2l1::filename(app_path), u"");
        }
        args.executable_path_ = app_path;
        args.default_screen_number_ = default_screen_number;
    }

    static constexpr std::uint8_t ENVIRONMENT_SLOT_MAIN = 1;

    bool applist_server::launch_app(const std::u16string &exe_path, const std::u16string &cmd, kernel::uid *thread_id,
                                    kernel::process *requester, const epoc::uid known_uid, std::function<void(kernel::process*)> app_exit_callback,
                                    const std::string *environment_main) {
        static constexpr std::size_t MINIMAL_LAUNCH_STACK_SIZE = 0x10000;
        static constexpr std::size_t MINIMAL_LAUNCH_STACK_SIZE_S3 = 0x80000;

        // Some S^3 and other OS apps has very low stack size for some reason. So we replace the stack size if it's too low
        // Note that on the actual source code, app is launched with possible stack override
        // For reference: see variable KMinApplicationStackSize and this line at file:
        // https://github.com/SymbianSource/oss.FCL.sf.mw.appsupport/blob/master/appfw/apparchitecture/apgrfx/apgstart.cpp#L164
        // Value of S^3 is based on the proud Doodle Farm (for some reason using 0.3mb of stack in a single function when in EXE it ask for 0.1mb)
        process_ptr pr = kern->spawn_new_process(exe_path, (legacy_level() < APA_LEGACY_LEVEL_MORDEN) ? cmd : u"",
            0, (kern->get_epoc_version() >= epocver::epoc95) ? MINIMAL_LAUNCH_STACK_SIZE_S3 : MINIMAL_LAUNCH_STACK_SIZE);

        if (!pr) {
            return false;
        }

        // Symbian 9.1 reads the command line from process environment slot 1.
        if (environment_main && !environment_main->empty()) {
            pr->set_arg_slot(ENVIRONMENT_SLOT_MAIN, reinterpret_cast<std::uint8_t *>(
                const_cast<char *>(environment_main->data())), environment_main->length());
        }

        if (thread_id)
            *thread_id = pr->get_primary_thread()->unique_id();

        if (requester) {
            requester->add_child_process(pr);
        }

        if (app_exit_callback) {
            pr->logon([app_exit_callback, this](kernel::process *pr) {
                auto child_processes = pr->get_child_processes();

                // Handle case where a subsequence UI process is spawned
                if (!child_processes.empty()) {
                    bool deferred_exit = false;

                    for (auto &child : child_processes) {
                        if (child->get_exit_type() == kernel::entity_exit_type::pending) {
                            auto pid = child->get_uid();

                            if (get_registration(pid)) {
                                child->logon([app_exit_callback](kernel::process *pr) {
                                    app_exit_callback(pr);
                                });

                                deferred_exit = true;
                            }
                        }
                    }

                    if (!deferred_exit) {
                        app_exit_callback(pr);
                    }
                } else {
                    app_exit_callback(pr);
                }
            });
        }

        if ((kern->get_epoc_version() < epocver::eka2) && known_uid) {
            kernel::process_uid_type current_uid_type = pr->get_uid_type();
            std::get<2>(current_uid_type) = known_uid;

            pr->set_uid_type(current_uid_type);
        }

        // Eikon connects to FBS before Windowserver. Host launch requests can
        // arrive while the prestarted ROM FBS is still scanning its font store.
        if (epoc::rom_fbs_enabled(kern->get_epoc_version())
            && !kern->get_by_name<service::server>("Fontbitmapserver")) {
            for (const auto &object : kern->get_process_list()) {
                auto *fbs = static_cast<kernel::process *>(object.get());
                if (common::compare_ignore_case(fbs->get_exe_path(), std::u16string(u"Z:\\System\\Libs\\fbserv.exe")) == 0
                    && fbs->get_exit_type() == kernel::entity_exit_type::pending) {
                    const auto pending_id = pr->unique_id();
                    auto *kernel = kern;
                    fbs->rendezvous([kernel, pending_id](int result) {
                        if (kernel->wipeout_in_progress()) return;
                        auto *pending = kernel->get_by_id<kernel::process>(pending_id);
                        if (!pending || pending->get_exit_type() != kernel::entity_exit_type::pending) return;
                        if (result == epoc::error_none) pending->run();
                        else pending->kill(kernel::entity_exit_type::terminate, u"FBS startup", result);
                    });
                    LOG_INFO(SERVICE_APPLIST, "Application launch waits for ROM FBS readiness");
                    return true;
                }
            }
        }
        return pr->run();
    }

    bool applist_server::launch_app(apa_app_registry &registry, epoc::apa::command_line &parameter, kernel::uid *thread_id,
                                    std::function<void(kernel::process*)> app_exit_callback) {
        // OPL game check
        io_system *io = sys->get_io_system();
        symfile app_file = io->open_file(registry.mandatory_info.app_path.to_std_string(nullptr), READ_MODE | BIN_MODE);

        if (app_file != nullptr) {
            static constexpr std::uint32_t OPL_APP_UID2 = 0x100055C1;
            static constexpr std::uint32_t OPL_LAUNCHER_UID = 0x10005D2E;

            std::uint32_t uid = 0;
            if (app_file->read_file(4, &uid, 1, 4) == 4) {
                if (uid == OPL_APP_UID2) {
                    std::u16string processed_app_path = registry.mandatory_info.app_path.to_std_string(nullptr);
                    if (processed_app_path.find_first_of(' ') != std::string::npos) {
                        processed_app_path.insert(processed_app_path.begin(), u'\"');
                        processed_app_path += u'\"';
                    }

                    // Put our app path in tail end
                    epoc::apa::command_line new_parameter = parameter;
                    new_parameter.tail_end_.resize((processed_app_path.length() + 1) * 2);

                    // OPL command: run no IPC
                    static constexpr std::uint8_t OPL_COMMAND_RUN_NO_IPC = 82;

                    new_parameter.tail_end_[0] = 0x00;
                    new_parameter.tail_end_[1] = OPL_COMMAND_RUN_NO_IPC;

                    std::memcpy(new_parameter.tail_end_.data() + 2, processed_app_path.data(), new_parameter.tail_end_.length());

                    apa_app_registry *launcher_reg = get_registration(OPL_LAUNCHER_UID);
                    if (!launcher_reg) {
                        LOG_ERROR(SERVICE_APPLIST, "OPL is not installed! Please install it!");
                        return false;
                    }

                    // Launch the OPL launcher
                    return launch_app(*launcher_reg, new_parameter, thread_id, app_exit_callback);
                }
            }
        }

        std::u16string executable_to_run;
        const bool document_given = !parameter.document_name_.empty();
        registry.get_launch_parameter(executable_to_run, parameter);

        if (kern->is_eka1() && sys->is_s80_device_active() && !document_given
            && ((parameter.launch_cmd_ == epoc::apa::command_create) || (parameter.launch_cmd_ == epoc::apa::command_open))) {
            // Series 80's application buttons and Desk start an application with EApaCommandRun and no document.
            // A Create command asks the application to make a new document instead, and Opera then never loads
            // its home page: the page stays blank and the status pane empty. An Open of the defaulted document
            // (the app's own name) makes Opera try to open "opera" and raise an error dialog.
            parameter.launch_cmd_ = epoc::apa::command_run;
            parameter.document_name_.clear();
        }

        const bool oldarch = (legacy_level() < APA_LEGACY_LEVEL_MORDEN);

        std::u16string apacmddat = parameter.to_string(oldarch);
        std::string environment_main;

        if (!oldarch && (kern->get_epoc_version() == epocver::epoc91)) {
            epoc::apa::command_line environment_parameter = parameter;
            environment_parameter.launch_cmd_ = epoc::apa::command_run;
            environment_parameter.document_name_.clear();

            environment_main = environment_parameter.to_buffer();
        }

        return launch_app(executable_to_run, apacmddat, thread_id, nullptr, registry.mandatory_info.uid, app_exit_callback,
            environment_main.empty() ? nullptr : &environment_main);
    }

    std::optional<apa_app_masked_icon_bitmap> applist_server::get_icon(apa_app_registry &registry, const std::size_t index) {
        epoc::bitwise_bitmap *real_bmp = nullptr;
        epoc::bitwise_bitmap *real_mask_bmp = nullptr;

        if (index >= registry.app_icons.size() / 2) {
            return std::nullopt;
        }

        if (registry.app_icons[index * 2].bmp_)
            real_bmp = registry.app_icons[index * 2].bmp_->bitmap_;
        else
            real_bmp = eka2l1::ptr<epoc::bitwise_bitmap>(registry.app_icons[index * 2].bmp_rom_addr_).get(sys->get_memory_system());

        if (!real_bmp) {
            return std::nullopt;
        }

        if (registry.app_icons[index * 2 + 1].bmp_)
            real_mask_bmp = registry.app_icons[index * 2 + 1].bmp_->bitmap_;
        else
            real_mask_bmp = eka2l1::ptr<epoc::bitwise_bitmap>(registry.app_icons[index * 2 + 1].bmp_rom_addr_).get(sys->get_memory_system());

        return std::make_optional(std::make_pair(real_bmp, real_mask_bmp));
    }

    std::size_t applist_server::pick_icon_pair_by_size(apa_app_registry &registry, const eka2l1::vec2 &size) {
        // Same rule as get_icon_by_size: the exact dimensions, else the largest icon whose area does not
        // exceed the requested area (Desk asks its own title icon as 50x64 of an AIF holding 64x50 and
        // 25x20, and shows the 64x50), else the smallest there is.
        const std::size_t pair_count = registry.app_icons.size() / 2;
        const std::int64_t wanted_area = static_cast<std::int64_t>(size.x) * size.y;

        std::size_t best = pair_count;
        std::int64_t best_area = -1;
        std::size_t smallest = 0;
        std::int64_t smallest_area = -1;

        for (std::size_t i = 0; i < pair_count; i++) {
            std::optional<apa_app_masked_icon_bitmap> candidate = get_icon(registry, i);
            if (!candidate.has_value() || !candidate->first) {
                continue;
            }

            const eka2l1::vec2 candidate_size = candidate->first->header_.size_pixels;
            if (candidate_size == size) {
                return i;
            }

            const std::int64_t area = static_cast<std::int64_t>(candidate_size.x) * candidate_size.y;
            if ((area <= wanted_area) && (area > best_area)) {
                best_area = area;
                best = i;
            }

            if ((smallest_area < 0) || (area < smallest_area)) {
                smallest_area = area;
                smallest = i;
            }
        }

        return (best < pair_count) ? best : smallest;
    }

    std::optional<apa_app_masked_icon_bitmap> applist_server::get_icon_by_size(apa_app_registry &registry, const eka2l1::vec2 &size) {
        const std::size_t pair_count = registry.app_icons.size() / 2;
        std::optional<apa_app_masked_icon_bitmap> chosen;

        for (std::size_t i = 0; i < pair_count; i++) {
            std::optional<apa_app_masked_icon_bitmap> candidate = get_icon(registry, i);

            if (candidate.has_value() && (candidate->first->header_.size_pixels == size)) {
                chosen = candidate;
            }
        }

        if (chosen.has_value()) {
            return chosen;
        }

        const std::int64_t wanted_area = static_cast<std::int64_t>(size.x) * size.y;
        std::int64_t smallest_diff = 0;

        for (std::size_t i = 0; i < pair_count; i++) {
            std::optional<apa_app_masked_icon_bitmap> candidate = get_icon(registry, i);

            if (!candidate.has_value()) {
                continue;
            }

            const eka2l1::vec2 candidate_size = candidate->first->header_.size_pixels;
            const std::int64_t diff = wanted_area - static_cast<std::int64_t>(candidate_size.x) * candidate_size.y;

            if ((diff >= 0) && (!chosen.has_value() || (diff < smallest_diff))) {
                smallest_diff = diff;
                chosen = candidate;
            }
        }

        return chosen;
    }

    std::optional<apa_app_masked_icon_bitmap> applist_server::get_list_icon(apa_app_registry &registry) {
        // S60 AIFs distinguish list and context icons by size, not by pair order.
        static const eka2l1::vec2 LEGACY_LIST_ICON_SIZE(42, 29);

        if (common::compare_ignore_case(eka2l1::path_extension(registry.rsc_path), u".aif") == 0) {
            std::optional<apa_app_masked_icon_bitmap> icon = get_icon_by_size(registry, LEGACY_LIST_ICON_SIZE);

            if (icon.has_value()) {
                return icon;
            }
        }

        // Preserve host launcher icons when no legacy list size fits or the resource is not an AIF.
        return get_icon(registry, 0);
    }

    void applist_server::add_app_uid_to_host_launch_name(const epoc::uid app_uid, const std::u16string &host_launch_name) {
        uids_app_to_executable.emplace(app_uid, host_launch_name);
    }
}
