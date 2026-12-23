/*
 * Copyright (c) 2026 EKA2L1 Team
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

// The monitoring half of RConnection (pre-reform opcodes 0x4A, 0x55 to 0x66): what Symbian's
// connection monitor server, and through it the Connection manager, lives on. The answers and error
// codes are those of esocksvr.dll and nifman.dll in the Nokia 9300 ROM.
//
// The notifications are long polls: a client asks again as soon as one completes, so a request with
// nothing to tell has to stay outstanding. Answering it at once makes the client spin.

#include <services/socket/connection.h>
#include <services/socket/server.h>

#include <system/epoc.h>
#include <utils/err.h>

#include <cstddef>
#include <cstring>
#include <limits>

namespace eka2l1::epoc::socket {
    static_assert(sizeof(interface_notification) == 0x10);
    static_assert(sizeof(subconnection_info) == 0x14);
    static_assert(sizeof(subconnection_event) == SUBCONNECTION_CLOSED_EVENT_SIZE);
    static_assert(offsetof(subconnection_event, sent) == SUBCONNECTION_OPENED_EVENT_SIZE);

    void connection_monitor::observe(const void *owner, std::function<void(const interface_notification &)> callback) {
        observers_[owner] = std::move(callback);
    }

    void connection_monitor::forget(const void *owner) {
        observers_.erase(owner);
    }

    void connection_monitor::notify(const connection_info &info, interface_change change) {
        const interface_notification event{ info, change };
        const auto callbacks = observers_;
        for (const auto &[owner, callback] : callbacks) {
            if (observers_.count(owner)) {
                callback(event);
            }
        }
    }

    std::uint64_t connection_monitor::set_alarm(std::int64_t microseconds, std::function<void()> callback) {
        const std::uint64_t alarm = ++next_alarm_;
        alarms_[alarm] = std::move(callback);
        if (schedule) {
            schedule(microseconds, alarm);
        }
        return alarm;
    }

    void connection_monitor::cancel_alarm(std::uint64_t alarm) {
        // The timer event itself may already be on its way; fire() then finds nothing to do.
        alarms_.erase(alarm);
    }

    void connection_monitor::fire(std::uint64_t alarm) {
        const auto found = alarms_.find(alarm);
        if (found != alarms_.end()) {
            const auto callback = std::move(found->second);
            alarms_.erase(found);
            callback();
        }
    }

    void connection_state::count_traffic(std::uint32_t bytes_sent, std::uint32_t bytes_received) {
        sent += bytes_sent;
        received += bytes_received;
        const auto callbacks = traffic_observers;
        for (const auto &[owner, callback] : callbacks) {
            if (traffic_observers.count(owner)) {
                callback();
            }
        }
    }

    std::uint32_t data_volume_target(std::uint32_t threshold, std::uint32_t absolute, std::uint32_t total) {
        return threshold ? total + threshold : absolute;
    }

    static void to_words(std::uint64_t time, std::uint32_t (&words)[2]) {
        words[0] = static_cast<std::uint32_t>(time);
        words[1] = static_cast<std::uint32_t>(time >> 32);
    }

    // The outstanding request, taken out of its slot, or nothing when its client is gone.
    static std::unique_ptr<service::ipc_context> take(std::unique_ptr<service::ipc_context> &slot) {
        auto request = std::move(slot);
        if (request && !request->sys->get_kernel_system()->is_thread_alive(request->msg->own_thr)) {
            request.reset();
        }
        return request;
    }

    static void cancel(std::unique_ptr<service::ipc_context> &slot) {
        if (auto request = take(slot)) {
            request->complete(epoc::error_cancel);
        }
    }

    template <typename T>
    static void answer(service::ipc_context *ctx, int slot, const T &data) {
        ctx->complete(ctx->write_data_to_descriptor_argument(slot, data) ? epoc::error_none : epoc::error_argument);
    }

    std::shared_ptr<connection_state> socket_connection_proxy::active_state() const {
        auto state = observed_state_.lock();
        return (state && state->active) ? state : nullptr;
    }

    void socket_connection_proxy::cancel_monitoring() {
        cancel(interface_request_);
        cancel(subconnection_request_);
        cancel(service_change_request_);
        cancel(data_sent_.request);
        cancel(data_received_.request);
        monitor_->cancel_alarm(activity_alarm_);
        cancel(activity_request_);
    }

    void socket_connection_proxy::interface_changed(const connection_state &state) {
        if (state.active == interface_active_) {
            return;
        }
        interface_active_ = state.active;

        if (!state.active) {
            // Nothing more will be carried: what waits for data on this interface ends with it.
            cancel(data_sent_.request);
            cancel(data_received_.request);
            monitor_->cancel_alarm(activity_alarm_);
            cancel(activity_request_);
        }

        if (!watching_subconnections_) {
            return;
        }
        subconnection_event event;
        event.type = state.active ? subconnection_event_opened : subconnection_event_closed;
        event.size = state.active ? SUBCONNECTION_OPENED_EVENT_SIZE : SUBCONNECTION_CLOSED_EVENT_SIZE;
        if (!state.active) {
            event.sent = state.sent;
            event.received = state.received;
            to_words(parent_->server<socket_server>()->get_kernel_object_owner()->universal_time(), event.time_closed);
        }
        for (const std::uint32_t id : { SUBCONNECTION_ENTIRE, SUBCONNECTION_ONLY }) {
            event.id = id;
            subconnection_events_.push_back(event);
        }
        deliver_subconnection_event();
    }

    void socket_connection_proxy::deliver_interface_event() {
        if (interface_events_.empty()) {
            return;
        }
        if (auto request = take(interface_request_)) {
            const interface_notification event = interface_events_.front();
            interface_events_.pop_front();
            answer(request.get(), 0, event);
        }
    }

    void socket_connection_proxy::deliver_subconnection_event() {
        if (subconnection_events_.empty()) {
            return;
        }
        if (auto request = take(subconnection_request_)) {
            const subconnection_event event = subconnection_events_.front();
            subconnection_events_.pop_front();
            const bool written = request->write_data_to_descriptor_argument(0,
                reinterpret_cast<const std::uint8_t *>(&event), event.size);
            request->complete(written ? epoc::error_none : epoc::error_argument);
        }
    }

    void socket_connection_proxy::all_interface_notification(service::ipc_context *ctx) {
        if (interface_request_) {
            ctx->complete(epoc::error_in_use);
            return;
        }
        if (ctx->get_argument_max_data_size(0) < sizeof(interface_notification)) {
            ctx->complete(epoc::error_argument);
            return;
        }
        if (!watching_interfaces_) {
            // Changes are kept for this client from its first request on, so none is lost between two.
            watching_interfaces_ = true;
            monitor_->observe(this, [this](const interface_notification &event) {
                interface_events_.push_back(event);
                deliver_interface_event();
            });
        }
        interface_request_ = ctx->move_to_new();
        deliver_interface_event();
    }

    void socket_connection_proxy::all_subconnection_notification(service::ipc_context *ctx) {
        if (subconnection_request_) {
            ctx->complete(epoc::error_in_use);
            return;
        }
        if (ctx->get_argument_max_data_size(0) < SUBCONNECTION_CLOSED_EVENT_SIZE) {
            ctx->complete(epoc::error_argument);
            return;
        }
        watching_subconnections_ = true;
        subconnection_request_ = ctx->move_to_new();
        deliver_subconnection_event();
    }

    void socket_connection_proxy::enumerate_subconnections(service::ipc_context *ctx) {
        if (!active_state()) {
            ctx->complete(epoc::error_not_ready);
            return;
        }
        answer(ctx, 0, SUBCONNECTION_ONLY);
    }

    void socket_connection_proxy::get_subconnection_info(service::ipc_context *ctx) {
        const auto state = active_state();
        if (!state) {
            ctx->complete(epoc::error_not_ready);
            return;
        }
        const auto index = ctx->get_argument_value<std::uint32_t>(0);
        const auto request = ctx->get_argument_value<std::string>(1);
        if (!index || !request || (request->size() != sizeof(subconnection_info))) {
            ctx->complete(epoc::error_argument);
            return;
        }
        subconnection_info info;
        std::memcpy(&info, request->data(), sizeof(info));
        if (info.type != 0) {
            ctx->complete(epoc::error_argument);
            return;
        }
        // Index 0 asks by the unique ID already in the client's buffer.
        if ((*index ? *index : info.id) != SUBCONNECTION_ONLY) {
            ctx->complete(epoc::error_not_found);
            return;
        }
        info = subconnection_info{};
        to_words(state->time_started, info.time_started);
        answer(ctx, 1, info);
    }

    void socket_connection_proxy::data_transferred(service::ipc_context *ctx) {
        const auto state = active_state();
        if (!state) {
            ctx->complete(epoc::error_not_ready);
            return;
        }
        const auto id = ctx->get_argument_value<std::uint32_t>(0);
        if (!id || (*id > SUBCONNECTION_ONLY)) {
            ctx->complete(epoc::error_not_found);
            return;
        }
        const bool written = ctx->write_data_to_descriptor_argument(1, state->sent)
            && ctx->write_data_to_descriptor_argument(2, state->received);
        ctx->complete(written ? epoc::error_none : epoc::error_argument);
    }

    void socket_connection_proxy::data_volume_notification(service::ipc_context *ctx, bool sent) {
        const auto state = active_state();
        if (!state) {
            ctx->complete(epoc::error_not_ready);
            return;
        }
        const auto id = ctx->get_argument_value<std::uint32_t>(0);
        const auto threshold = ctx->get_argument_value<std::uint32_t>(1);
        const auto volume = ctx->get_argument_data_from_descriptor<std::uint32_t>(2);
        if (!id || (*id > SUBCONNECTION_ONLY) || !threshold || !volume) {
            ctx->complete(epoc::error_argument);
            return;
        }
        data_volume_request &waiting = sent ? data_sent_ : data_received_;
        if (waiting.request) {
            ctx->complete(epoc::error_in_use);
            return;
        }
        waiting.target = data_volume_target(*threshold, *volume, sent ? state->sent : state->received);
        waiting.request = ctx->move_to_new();
        check_data_volumes(*state);
    }

    void socket_connection_proxy::check_data_volumes(const connection_state &state) {
        if (data_sent_.request && (state.sent >= data_sent_.target)) {
            if (auto request = take(data_sent_.request)) {
                answer(request.get(), 2, state.sent);
            }
        }
        if (data_received_.request && (state.received >= data_received_.target)) {
            if (auto request = take(data_received_.request)) {
                answer(request.get(), 2, state.received);
            }
        }
    }

    void socket_connection_proxy::is_connection_active(service::ipc_context *ctx) {
        const auto state = active_state();
        if (!state) {
            ctx->complete(epoc::error_not_ready);
            return;
        }
        const auto id = ctx->get_argument_value<std::uint32_t>(0);
        const auto seconds = ctx->get_argument_value<std::uint32_t>(1);
        const auto known = ctx->get_argument_data_from_descriptor<std::uint32_t>(2);
        // The ROM counts microseconds in a TInt.
        if (!id || (*id > SUBCONNECTION_ONLY) || !seconds || !known
            || (*seconds > std::numeric_limits<std::int32_t>::max() / 1000000)) {
            ctx->complete(epoc::error_argument);
            return;
        }
        if (activity_request_) {
            ctx->complete(epoc::error_in_use);
            return;
        }
        activity_request_ = ctx->move_to_new();
        arm_activity_alarm(*state);
    }

    void socket_connection_proxy::arm_activity_alarm(const connection_state &state) {
        activity_sent_ = state.sent;
        activity_received_ = state.received;
        // Never a zero period: the check would re-arm itself without letting the guest run.
        const std::int64_t seconds = activity_request_->get_argument_value<std::uint32_t>(1).value_or(1);
        activity_alarm_ = monitor_->set_alarm((seconds ? seconds : 1) * 1000000, [this]() { check_activity(); });
    }

    void socket_connection_proxy::check_activity() {
        const auto state = active_state();
        if (!activity_request_ || !activity_request_->sys->get_kernel_system()->is_thread_alive(activity_request_->msg->own_thr)) {
            activity_request_.reset();
            return;
        }
        if (!state) {
            cancel(activity_request_);
            return;
        }
        // Tell the client only when its idea of the connection, active or idle, has become wrong.
        const std::uint32_t active = (state->sent != activity_sent_) || (state->received != activity_received_);
        const auto known = activity_request_->get_argument_data_from_descriptor<std::uint32_t>(2);
        if (known && ((*known != 0) == (active != 0))) {
            arm_activity_alarm(*state);
            return;
        }
        if (auto request = take(activity_request_)) {
            answer(request.get(), 2, active);
        }
    }

    bool socket_connection_proxy::dispatch_monitoring(service::ipc_context *ctx) {
        switch (ctx->msg->function) {
        case socket_cn_service_change_notification:
            // The host access point never changes its service: this one waits until it is cancelled.
            if (service_change_request_) {
                ctx->complete(epoc::error_in_use);
            } else {
                service_change_request_ = ctx->move_to_new();
            }
            return true;

        case socket_cn_all_interface_notification:
            all_interface_notification(ctx);
            return true;

        case socket_cn_all_subconnection_notification:
            all_subconnection_notification(ctx);
            return true;

        case socket_cn_enumerate_subconnections:
            enumerate_subconnections(ctx);
            return true;

        case socket_cn_get_subconnection_info:
            get_subconnection_info(ctx);
            return true;

        case socket_cn_data_transferred:
            data_transferred(ctx);
            return true;

        case socket_cn_data_sent_notification:
        case socket_cn_data_received_notification:
            data_volume_notification(ctx, ctx->msg->function == socket_cn_data_sent_notification);
            return true;

        case socket_cn_is_connection_active:
            is_connection_active(ctx);
            return true;

        case socket_cn_cancel_service_change_notification:
            cancel(service_change_request_);
            break;

        case socket_cn_cancel_all_interface_notification:
            cancel(interface_request_);
            break;

        case socket_cn_cancel_all_subconnection_notification:
            cancel(subconnection_request_);
            break;

        case socket_cn_cancel_data_transferred:
            // Answered on arrival, so there is never one to cancel.
            break;

        case socket_cn_cancel_data_sent_notification:
            cancel(data_sent_.request);
            break;

        case socket_cn_cancel_data_received_notification:
            cancel(data_received_.request);
            break;

        case socket_cn_cancel_is_connection_active:
            monitor_->cancel_alarm(activity_alarm_);
            cancel(activity_request_);
            break;

        default:
            return false;
        }

        ctx->complete(epoc::error_none);
        return true;
    }
}
