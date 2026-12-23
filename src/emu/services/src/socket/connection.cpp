/*
 * Copyright (c) 2020 EKA2L1 Team
 * 
 * This file is part of EKA2L1 project.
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

#include <services/socket/common.h>
#include <services/socket/connection.h>
#include <services/socket/server.h>
#include <services/socket/socket.h>
#include <services/centralrepo/centralrepo.h>

#include <common/cvt.h>
#include <common/log.h>
#include <utils/err.h>
#include <system/epoc.h>
#include <algorithm>
#include <cstring>
#include <iterator>

namespace eka2l1::epoc::socket {
    connection_state::~connection_state() {
        if (active) {
            advance(conn_progress_link_layer_closed);
            advance(conn_progress_connection_closed);
        }
    }

    void connection_state::advance(std::int32_t new_stage) {
        const bool was_active = active;
        stage = new_stage;
        active = new_stage == conn_progress_connection_opened || new_stage == conn_progress_link_layer_open;
        const auto callbacks = observers;
        for (const auto &[owner, callback] : callbacks) {
            if (observers.count(owner)) {
                callback(new_stage);
            }
        }
        if (active != was_active) {
            if (auto hub = monitor.lock()) {
                hub->notify(info, active ? interface_change_up : interface_change_down);
            }
        }
    }

    std::shared_ptr<connection_state> connection_registry::create() {
        states_.erase(std::remove_if(states_.begin(), states_.end(),
            [](const auto &state) { return state.expired(); }), states_.end());
        auto state = std::make_shared<connection_state>();
        state->monitor = monitor_;
        states_.push_back(state);
        return state;
    }

    std::vector<connection_info> connection_registry::enumerate() {
        std::vector<connection_info> result;
        for (const auto &weak : states_) {
            auto state = weak.lock();
            if (state && state->active && std::none_of(result.begin(), result.end(), [&](const auto &info) {
                    return info.iap_id == state->info.iap_id && info.network_id == state->info.network_id;
                })) {
                result.push_back(state->info);
            }
        }
        return result;
    }

    std::shared_ptr<connection_state> connection_registry::find(const connection_info &info) {
        for (const auto &weak : states_) {
            auto state = weak.lock();
            if (state && state->active && state->info.iap_id == info.iap_id && state->info.network_id == info.network_id) {
                return state;
            }
        }
        return nullptr;
    }

    bool connection_reference::enable_clone(const std::string &data) {
        if (data.size() != sizeof(security_policy)) {
            return false;
        }
        security_policy policy;
        std::memcpy(&policy, data.data(), sizeof(policy));
        if (policy.type > security_policy::v3) {
            return false;
        }
        const auto valid_cap = [](std::uint8_t cap) { return cap < cap_limit || cap == 0xFF; };
        if ((policy.type >= security_policy::c3 && !std::all_of(policy.caps, policy.caps + 3, valid_cap))
            || (policy.type == security_policy::c7 && !std::all_of(policy.extra_caps, policy.extra_caps + 4, valid_cap))) {
            return false;
        }
        clone_policy = policy;
        clone_enabled = true;
        return true;
    }

    std::shared_ptr<connection_reference> connection_registry::create_reference() {
        for (auto it = references_.begin(); it != references_.end();) {
            it = it->second.expired() ? references_.erase(it) : std::next(it);
        }
        auto reference = std::make_shared<connection_reference>();
        const auto number = std::to_string(++next_reference_);
        reference->name = u"Connection_" + std::u16string(number.begin(), number.end());
        references_[reference->name] = reference;
        return reference;
    }

    std::int32_t connection_registry::clone(const std::u16string &name, const security_info &caller,
        std::shared_ptr<connection_state> &state) {
        state.reset();
        const auto found = references_.find(name);
        auto reference = found == references_.end() ? nullptr : found->second.lock();
        if (!reference) {
            return epoc::error_not_found;
        }
        security_info missing;
        if (!reference->clone_enabled || !reference->clone_policy.check(caller, missing)) {
            return epoc::error_permission_denied;
        }
        auto source = reference->state.lock();
        if (!source || !source->active) {
            return epoc::error_not_ready;
        }
        state = std::move(source);
        return epoc::error_none;
    }

    connection::connection(protocol *pr, saddress dest)
        : pr_(pr)
        , sock_(nullptr)
        , dest_(dest) {
    }

    std::size_t connection::register_progress_advance_callback(progress_advance_callback cb) {
        return progress_callbacks_.add(cb);
    }

    bool connection::remove_progress_advance_callback(const std::size_t handle) {
        return progress_callbacks_.remove(handle);
    }

    socket_connection_proxy::socket_connection_proxy(socket_client_session *parent, connection *conn)
        : socket_subsession(parent)
        , conn_(conn)
        , progress_reported_(false) {
        auto &registry = parent_->server<socket_server>()->connections();
        reference_ = registry.create_reference();
        monitor_ = registry.monitor();
    }

    socket_connection_proxy::~socket_connection_proxy() {
        if (auto state = observed_state_.lock()) {
            state->observers.erase(this);
            state->traffic_observers.erase(this);
        }
        cancel_progress();
        cancel_monitoring();
        monitor_->forget(this);
    }

    void socket_connection_proxy::bind_state(const std::shared_ptr<connection_state> &state, bool monitor) {
        if (auto previous = observed_state_.lock()) {
            previous->observers.erase(this);
            previous->traffic_observers.erase(this);
        }
        observed_state_ = state;
        reference_->state = state;
        state_ = monitor ? nullptr : state;
        interface_active_ = state->active;
        // The state outlives its observers' calls, also when its own destructor makes them.
        state->observers[this] = [this, source = state.get()](std::int32_t stage) {
            set_progress(stage);
            interface_changed(*source);
        };
        state->traffic_observers[this] = [this, source = state.get()]() { check_data_volumes(*source); };
        set_progress(state->stage);
    }

    std::int32_t socket_connection_proxy::clone_from(const std::u16string &name, const security_info &caller) {
        std::shared_ptr<connection_state> state;
        const auto result = parent_->server<socket_server>()->connections().clone(name, caller, state);
        if (result == epoc::error_none) {
            bind_state(state);
        }
        return result;
    }

    void socket_connection_proxy::name(service::ipc_context *ctx) {
        ctx->complete(ctx->write_arg(0, reference_->name) ? epoc::error_none : epoc::error_argument);
    }

    void socket_connection_proxy::control(service::ipc_context *ctx) {
        std::optional<std::uint32_t> level;
        std::optional<std::uint32_t> option;
        if (ctx->sys->get_symbian_version_use() < epocver::epoc95) {
            // Pre-reform Control packages the option in slot 0 and puts the level in slot 1.
            const auto data = ctx->get_argument_value<std::string>(0);
            if (!data || data->size() != sizeof(connection_control_description)) {
                ctx->complete(epoc::error_argument);
                return;
            }
            connection_control_description description;
            std::memcpy(&description, data->data(), sizeof(description));
            option = description.option;
            level = ctx->get_argument_value<std::uint32_t>(1);
        } else {
            level = ctx->get_argument_value<std::uint32_t>(0);
            option = ctx->get_argument_value<std::uint32_t>(1);
        }
        if (level != 1 || (option != 0x20000005 && option != 0x20000006)) {
            ctx->complete(epoc::error_not_supported);
            return;
        }
        if (option == 0x20000006) {
            reference_->clone_enabled = false;
        } else {
            const auto policy = ctx->get_argument_value<std::string>(2);
            if (!policy || !reference_->enable_clone(*policy)) {
                ctx->complete(epoc::error_argument);
                return;
            }
        }
        ctx->complete(epoc::error_none);
    }

    void socket_connection_proxy::attach(service::ipc_context *ctx) {
        const auto type = ctx->get_argument_value<std::uint32_t>(0);
        const auto data = ctx->get_argument_value<std::string>(1);
        if (!type || *type > 1 || !data || data->size() != sizeof(connection_info)) {
            ctx->complete(epoc::error_argument);
            return;
        }
        connection_info info;
        std::memcpy(&info, data->data(), sizeof(info));
        if ((info.version & 0xFF) != 1) {
            ctx->complete(epoc::error_not_supported);
            return;
        }
        auto state = parent_->server<socket_server>()->connections().find(info);
        if (!state) {
            ctx->complete(epoc::error_not_found);
            return;
        }
        // Monitor attachments observe the interface without extending its lifetime.
        bind_state(state, *type == 1);
        ctx->complete(epoc::error_none);
    }

    void socket_connection_proxy::cancel_progress() {
        if (progress_request_) {
            if (progress_request_->sys->get_kernel_system()->is_thread_alive(progress_request_->msg->own_thr)) {
                progress_request_->complete(epoc::error_cancel);
            }
            progress_request_.reset();
        }
    }

    void socket_connection_proxy::set_progress(std::int32_t stage) {
        progress_ = {stage, 0};
        progress_reported_ = false;
        if (progress_request_) {
            auto request = std::move(progress_request_);
            if (request->sys->get_kernel_system()->is_thread_alive(request->msg->own_thr)) {
                progress_notify(request.get());
            }
        }
    }

    void socket_connection_proxy::progress_notify(service::ipc_context *ctx) {
        if (progress_request_) {
            ctx->complete(epoc::error_in_use);
            return;
        }
        if (ctx->get_argument_max_data_size(0) < sizeof(progress_)) {
            ctx->complete(epoc::error_argument);
            return;
        }
        const auto selected = ctx->get_argument_value<std::int32_t>(1).value_or(0);
        if (!progress_reported_ && progress_.stage_ && (!selected || selected == progress_.stage_)) {
            ctx->complete(ctx->write_data_to_descriptor_argument(0, progress_) ? epoc::error_none : epoc::error_argument);
            progress_reported_ = true;
        } else {
            progress_request_ = ctx->move_to_new();
        }
    }

    // Symbian OS 7.0s (EKA1) keeps CommDB in a DBMS file (C:\System\Data\Cdbv3.dat) that only guest code reads,
    // and it has no CommsDat repository (0xCCCCCC00). The HLE sockets already use the host network, so on EKA1 every
    // RConnection is an always-connected host access point: it takes the IAP the client asked for (or 1), needs no
    // agent, no NIF and no dialog, and reports KConnectionOpen then KLinkLayerOpen at once.
    static constexpr std::uint32_t EKA1_HOST_IAP = 1;
    static constexpr std::uint32_t EKA1_HOST_NETWORK = 1;
    static constexpr std::uint32_t EKA1_HOST_SERVICE = 1;
    // The 9300 ROM's own CommDB already has two LAN bearer records (WLAN, RNDIS) as 1 and 2,
    // so the host access point's bearer record is 3, not 1 (verified against the real database).
    static constexpr std::uint32_t EKA1_HOST_BEARER = 3;
    static const std::u16string EKA1_HOST_IAP_NAME = u"Host network";
    static const std::u16string EKA1_HOST_SERVICE_TYPE = u"LANService";
    static const std::u16string EKA1_HOST_BEARER_TYPE = u"LANBearer";

    static bool is_eka1_commdb(service::ipc_context *ctx) {
        return ctx->sys->get_kernel_system()->is_eka1();
    }

    void socket_connection_proxy::start_with(service::ipc_context *ctx, const connection_info &info) {
        auto &registry = parent_->server<socket_server>()->connections();
        auto state = registry.find(info);
        if (!state) {
            state = registry.create();
            state->info = info;
            state->time_started = ctx->sys->get_kernel_system()->universal_time();
        }
        bind_state(state);
        if (!state->active) {
            state->advance(conn_progress_connection_opened);
            state->advance(conn_progress_link_layer_open);
        }
        ctx->complete(epoc::error_none);
    }

    void socket_connection_proxy::start(service::ipc_context *ctx, bool with_preferences) {
        std::uint32_t iap = 0;
        std::uint32_t network = 0;
        std::uint32_t dialog = 0;
        if (with_preferences) {
            const auto preferences = ctx->get_argument_value<std::string>(0);
            if (!preferences || preferences->size() < 24) {
                ctx->complete(epoc::error_argument);
                return;
            }
            std::uint16_t extension = 0;
            std::memcpy(&extension, preferences->data(), sizeof(extension));
            if (extension != 1) {
                ctx->complete(epoc::error_not_supported);
                return;
            }
            // TConnPref's four-byte header (SConnPref::iExtensionId) precedes SCommDbConnPref
            // {iIapId, iNetId, iDialogPref, iDirection, iBearerSet} (commdbconnpref.h, 7.0s onwards).
            std::memcpy(&iap, preferences->data() + 4, sizeof(iap));
            std::memcpy(&network, preferences->data() + 8, sizeof(network));
            std::memcpy(&dialog, preferences->data() + 12, sizeof(dialog));
        }

        auto *cenrep = reinterpret_cast<central_repo_server *>(ctx->sys->get_kernel_system()
            ->get_by_name<service::server>(CENTRAL_REPO_SERVER_NAME));
        auto *repo = cenrep ? cenrep->load_repo_with_lookup(ctx->sys->get_io_system(),
            ctx->sys->get_device_manager(), 0xCCCCCC00) : nullptr;
        if (!repo) {
            if (!is_eka1_commdb(ctx)) {
                ctx->complete(epoc::error_not_found);
                return;
            }
            const connection_info info{1, iap ? iap : EKA1_HOST_IAP, network ? network : EKA1_HOST_NETWORK};
            LOG_INFO(SERVICE_ESOCK, "RConnection::Start{} on EKA1: host access point up (asked IAP {}, network {}, "
                "dialog pref {}; using IAP {}, network {})", with_preferences ? "(TConnPref)" : "()", iap, network,
                dialog, info.iap_id, info.network_id);
            start_with(ctx, info);
            return;
        }
        repo->access_count--;
        if (!iap) {
            for (std::uint32_t id = 1; id < 255; id++) {
                if (repo->find_entry(0x02820000 | (id << 8))) {
                    iap = id;
                    break;
                }
            }
        }
        auto *network_entry = iap && iap < 255 ? repo->find_entry(0x02870000 | (iap << 8)) : nullptr;
        if (!network_entry || network_entry->data.etype != central_repo_entry_type::integer) {
            ctx->complete(epoc::error_not_found);
            return;
        }
        start_with(ctx, connection_info{1, iap, static_cast<std::uint32_t>(network_entry->data.intd)});
    }

    void socket_connection_proxy::enumerate(service::ipc_context *ctx) {
        snapshot_ = parent_->server<socket_server>()->connections().enumerate();
        ctx->complete(ctx->write_data_to_descriptor_argument(0, static_cast<std::uint32_t>(snapshot_.size()))
            ? epoc::error_none : epoc::error_argument);
    }

    void socket_connection_proxy::get_info(service::ipc_context *ctx) {
        const auto index = ctx->get_argument_value<std::uint32_t>(0);
        if (!index || !*index || *index > snapshot_.size()) {
            ctx->complete(epoc::error_argument);
            return;
        }
        ctx->complete(ctx->write_data_to_descriptor_argument(1, snapshot_[*index - 1])
            ? epoc::error_none : epoc::error_argument);
    }

    void socket_connection_proxy::get_int_setting(service::ipc_context *ctx) {
        const auto name = ctx->get_argument_value<std::u16string>(0);
        const auto state = observed_state_.lock();
        if (!state || !state->active) {
            ctx->complete(epoc::error_not_ready);
        } else if (name == u"IAP\\Id" || name == u"IAP\\IAPNetwork") {
            const auto value = name == u"IAP\\Id" ? state->info.iap_id : state->info.network_id;
            ctx->complete(ctx->write_data_to_descriptor_argument(1, value) ? epoc::error_none : epoc::error_argument);
        } else if (is_eka1_commdb(ctx) && (name == u"IAP\\IAPService" || name == u"IAP\\IAPBearer")) {
            // The host access point's service and bearer records: LANService is record 1,
            // LANBearer is record 3 (the ROM's CommDB already has WLAN and RNDIS as 1 and 2).
            const std::uint32_t value = (name == u"IAP\\IAPBearer") ? EKA1_HOST_BEARER : EKA1_HOST_SERVICE;
            ctx->complete(ctx->write_data_to_descriptor_argument(1, value) ? epoc::error_none : epoc::error_argument);
        } else {
            LOG_TRACE(SERVICE_ESOCK, "RConnection::GetIntSetting({}) not served", name ? common::ucs2_to_utf8(*name) : "?");
            ctx->complete(epoc::error_not_found);
        }
    }

    void socket_connection_proxy::get_des_setting(service::ipc_context *ctx) {
        const auto name = ctx->get_argument_value<std::u16string>(0);
        const auto state = observed_state_.lock();
        if (!state || !state->active) {
            ctx->complete(epoc::error_not_ready);
            return;
        }
        if (is_eka1_commdb(ctx)) {
            const std::u16string *value = nullptr;
            if (name == u"IAP\\Name") {
                value = &EKA1_HOST_IAP_NAME;
            } else if (name == u"IAP\\IAPServiceType") {
                value = &EKA1_HOST_SERVICE_TYPE;
            } else if (name == u"IAP\\IAPBearerType") {
                value = &EKA1_HOST_BEARER_TYPE;
            }
            if (!value) {
                LOG_TRACE(SERVICE_ESOCK, "RConnection::GetDesSetting({}) not served", name ? common::ucs2_to_utf8(*name) : "?");
                ctx->complete(epoc::error_not_found);
                return;
            }
            if (value->size() > ctx->get_argument_max_data_size(1)) {
                ctx->complete(epoc::error_overflow);
                return;
            }
            ctx->complete(ctx->write_arg(1, *value) ? epoc::error_none : epoc::error_argument);
            return;
        }
        std::uint32_t field = 0;
        if (name == u"IAP\\Name") {
            field = 0x02820000;
        } else if (name == u"IAP\\IAPServiceType") {
            field = 0x02830000;
        } else if (name == u"IAP\\IAPBearerType") {
            field = 0x02850000;
        }
        auto *cenrep = reinterpret_cast<central_repo_server *>(ctx->sys->get_kernel_system()
            ->get_by_name<service::server>(CENTRAL_REPO_SERVER_NAME));
        auto *repo = field && cenrep ? cenrep->load_repo_with_lookup(ctx->sys->get_io_system(),
            ctx->sys->get_device_manager(), 0xCCCCCC00) : nullptr;
        if (repo) {
            repo->access_count--;
        }
        const auto *entry = repo ? repo->find_entry(field | (state->info.iap_id << 8)) : nullptr;
        if (!entry || entry->data.etype != central_repo_entry_type::string) {
            ctx->complete(epoc::error_not_found);
            return;
        }
        const auto &value = entry->data.strd;
        if (value.size() > ctx->get_argument_max_data_size(1)) {
            ctx->complete(epoc::error_overflow);
            return;
        }
        ctx->complete(ctx->write_data_to_descriptor_argument(1,
            reinterpret_cast<const std::uint8_t *>(value.data()), static_cast<std::uint32_t>(value.size()))
            ? epoc::error_none : epoc::error_argument);
    }

    void socket_connection_proxy::dispatch(service::ipc_context *ctx) {
        LOG_TRACE(SERVICE_ESOCK, "RConnection request 0x{:X} ({})", ctx->msg->function, ctx->msg->request_sts ? "async" : "sync");
        if (parent_->is_oldarch()) {
            switch (ctx->msg->function) {
            
            default:
                LOG_ERROR(SERVICE_ESOCK, "Unimplemented socket connection opcode: {}", ctx->msg->function);
                ctx->complete(epoc::error_none);

                break;
            }
        } else {
            if (ctx->sys->get_symbian_version_use() >= epocver::epoc95) {
                switch (ctx->msg->function) {
                case socket_reform_cn_name:
                    name(ctx);
                    break;

                case socket_reform_cn_control:
                    control(ctx);
                    break;

                default:
                    LOG_ERROR(SERVICE_ESOCK, "Unimplemented socket connection opcode: {}", ctx->msg->function);
                    ctx->complete(epoc::error_none);

                    break;
                }
            } else {
                switch (ctx->msg->function) {
                case socket_cn_name:
                    name(ctx);
                    break;

                case socket_cn_control:
                    control(ctx);
                    break;

                case socket_cn_close:
                    parent_->subsessions_.remove(id_);
                    ctx->complete(epoc::error_none);
                    break;

                case socket_cn_start_default:
                case socket_cn_start:
                    start(ctx, ctx->msg->function == socket_cn_start);
                    break;

                case socket_cn_enumerate_connections:
                    enumerate(ctx);
                    break;

                case socket_cn_get_connection_info:
                    get_info(ctx);
                    break;

                case socket_cn_get_int_setting:
                    get_int_setting(ctx);
                    break;

                case socket_cn_get_des_setting:
                    get_des_setting(ctx);
                    break;

                case socket_cn_attach:
                    attach(ctx);
                    break;

                case socket_cn_stop: {
                    const auto state = observed_state_.lock();
                    if (!state || !state->active) {
                        ctx->complete(epoc::error_not_ready);
                        break;
                    }
                    state->advance(conn_progress_link_layer_closed);
                    state->advance(conn_progress_connection_closed);
                    ctx->complete(epoc::error_none);
                    break;
                }

                case socket_cn_progress:
                    ctx->complete(ctx->write_data_to_descriptor_argument(0, progress_) ? epoc::error_none : epoc::error_argument);
                    break;

                case socket_cn_last_progress_error:
                    ctx->complete(ctx->write_data_to_descriptor_argument(0, conn_progress{}) ? epoc::error_none : epoc::error_argument);
                    break;

                case socket_cn_cancel_progress_notification:
                    cancel_progress();
                    ctx->complete(epoc::error_none);
                    break;

                case socket_cm_api_ext_interface_send_receive:
                    // Async, but we should complete it in sometimes
                    // Complete with not right result will create stuck or crash sometimes
                    break;

                case socket_cn_progress_notification:
                    progress_notify(ctx);
                    break;

                default:
                    if (dispatch_monitoring(ctx)) {
                        break;
                    }
                    LOG_ERROR(SERVICE_ESOCK, "Unimplemented socket connection opcode: {}", ctx->msg->function);
                    ctx->complete(epoc::error_none);

                    break;
                }
            }
        }
    }
}
