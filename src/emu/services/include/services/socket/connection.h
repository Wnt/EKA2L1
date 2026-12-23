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

#pragma once

#include <common/container.h>
#include <services/socket/common.h>
#include <utils/sec.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <map>
#include <string>
#include <vector>

namespace eka2l1 {
    class socket_server;
}

namespace eka2l1::epoc::socket {
    struct protocol;
    struct socket;

    struct conn_preferences {
        std::uint32_t reserved_;
    };

    enum conn_progress_generic_stage {
        conn_progress_connection_opened = 3500,
        conn_progress_connection_closed = 4500,
        conn_progress_link_layer_open = 7000,
        conn_progress_link_layer_closed = 8000
    };

    struct conn_progress {
        std::int32_t stage_;
        std::int32_t error_;
    };

    struct connection_info {
        std::uint32_t version = 1;
        std::uint32_t iap_id = 0;
        std::uint32_t network_id = 0;
    };

    struct connection_control_description {
        std::uint32_t option;
        std::uint32_t descriptor;
        std::uint32_t max_length;
    };

    // The connection monitoring half of RConnection, laid out as Symbian OS 7.0s' esocksvr.dll and
    // nifman.dll write it. A TTime is kept as two words: the EKA1 structures are only word aligned.
    enum interface_change : std::int32_t {
        interface_change_up = 0,
        interface_change_down = 1
    };

    struct interface_notification {
        connection_info info;
        std::int32_t state = interface_change_up;
    };

    // An interface has one sub-connection of its own; 0 names the connection as a whole.
    static constexpr std::uint32_t SUBCONNECTION_ENTIRE = 0;
    static constexpr std::uint32_t SUBCONNECTION_ONLY = 1;

    struct subconnection_info {
        std::uint32_t version = 2;
        std::uint32_t id = SUBCONNECTION_ONLY;
        std::uint32_t type = 0;
        std::uint32_t time_started[2] = { 0, 0 };
    };

    enum subconnection_event_type : std::uint32_t {
        subconnection_event_opened = 0,
        subconnection_event_closed = 1
    };

    struct subconnection_event {
        std::uint32_t id = SUBCONNECTION_ENTIRE;
        std::uint32_t type = subconnection_event_opened;
        std::uint32_t size = 0;
        // Only in a closed event.
        std::uint32_t sent = 0;
        std::uint32_t received = 0;
        std::uint32_t time_closed[2] = { 0, 0 };
    };

    static constexpr std::uint32_t SUBCONNECTION_OPENED_EVENT_SIZE = 0x0C;
    static constexpr std::uint32_t SUBCONNECTION_CLOSED_EVENT_SIZE = 0x1C;

    /**
     * @brief What every RConnection hears of, attached to an interface or not: interfaces going up
     *        and down, and the alarms of the requests that wait on time.
     *
     * Shared with the connection states and the clients' connections, which may outlive the server's
     * registry when the emulator shuts down.
     */
    class connection_monitor {
        std::map<const void *, std::function<void(const interface_notification &)>> observers_;
        std::map<std::uint64_t, std::function<void()>> alarms_;
        std::uint64_t next_alarm_ = 0;

    public:
        // Asks the emulated timer to call fire() with the alarm's number after some microseconds.
        std::function<void(std::int64_t, std::uint64_t)> schedule;

        void observe(const void *owner, std::function<void(const interface_notification &)> callback);
        void forget(const void *owner);
        void notify(const connection_info &info, interface_change change);

        std::uint64_t set_alarm(std::int64_t microseconds, std::function<void()> callback);
        void cancel_alarm(std::uint64_t alarm);
        void fire(std::uint64_t alarm);
    };

    struct connection_state {
        connection_info info;
        bool active = false;
        std::int32_t stage = 0;
        std::map<const void *, std::function<void(std::int32_t)>> observers;

        std::uint64_t time_started = 0;
        std::uint32_t sent = 0;
        std::uint32_t received = 0;
        std::map<const void *, std::function<void()>> traffic_observers;
        std::weak_ptr<connection_monitor> monitor;

        ~connection_state();
        void advance(std::int32_t new_stage);

        // Data carried for the sockets opened on this connection. Call with the kernel locked.
        void count_traffic(std::uint32_t bytes_sent, std::uint32_t bytes_received);
    };

    /**
     * @brief When a DataSent/DataReceivedNotificationRequest is due.
     *
     * @param threshold     Bytes from now on, or 0 when the client gives the absolute volume.
     * @param absolute      The volume the client passed in its buffer.
     * @param total         The volume carried so far.
     */
    std::uint32_t data_volume_target(std::uint32_t threshold, std::uint32_t absolute, std::uint32_t total);

    struct connection_reference {
        std::u16string name;
        std::weak_ptr<connection_state> state;
        bool clone_enabled = false;
        security_policy clone_policy;

        bool enable_clone(const std::string &policy);
    };

    class connection_registry {
        std::vector<std::weak_ptr<connection_state>> states_;
        std::map<std::u16string, std::weak_ptr<connection_reference>> references_;
        std::uint64_t next_reference_ = 0;
        std::shared_ptr<connection_monitor> monitor_ = std::make_shared<connection_monitor>();

    public:
        const std::shared_ptr<connection_monitor> &monitor() const { return monitor_; }

        std::shared_ptr<connection_state> create();
        std::shared_ptr<connection_state> find(const connection_info &info);
        std::vector<connection_info> enumerate();
        std::shared_ptr<connection_reference> create_reference();
        std::int32_t clone(const std::u16string &name, const security_info &caller,
            std::shared_ptr<connection_state> &state);
    };

    using progress_advance_callback = std::function<void(conn_progress *)>;

    enum setting_type {
        setting_type_bool,
        setting_type_int,
        setting_type_des
    };

    struct connection {
    protected:
        common::identity_container<progress_advance_callback> progress_callbacks_;

        protocol *pr_; ///< Connection protocol.
        socket *sock_; ///< Connect requester.
        saddress dest_; ///< The target address to connect to.

    public:
        explicit connection(protocol *pr, saddress dest);

        std::size_t register_progress_advance_callback(progress_advance_callback cb);
        bool remove_progress_advance_callback(const std::size_t handle);

        void set_source_socket(socket *sock) {
            sock_ = sock;
        }

        /**
         * @brief Get connection setting.
         * 
         * @param setting_name      Lookup string in form of CommsDB <table_name>\<column_name>. Invalid form will fail.
         * @param type              The type of setting to get.
         * @param dest_buffer       Destination buffer holding setting data.
         * @param avail_size        Maximum data destination buffer can hold.
         * 
         * @returns (size_t)(-1) on failure, else the written size to the buffer.
         */
        virtual std::size_t get_setting(const std::u16string &setting_name, const setting_type type, std::uint8_t *dest_buffer,
            std::size_t avail_size)
            = 0;
    };

    /**
     * @brief Plug-in that helps choosing a connection. This includes a target protocol and target address.
     * 
     * For example, in Symbian, there may be dialog which let you choose to either access GPRS or WLAN, and
     * choose the internet access point you desired. This is all done by connect agent.
     */
    struct connect_agent {
    protected:
        socket_server *sock_serv_;

    public:
        explicit connect_agent(socket_server *serv)
            : sock_serv_(serv) {
        }

        virtual std::u16string agent_name() const = 0;

        /**
         * @brief       Initiatiate new connection, which protocols are choosen through agent-based methods.
         * 
         * @param       prefs       Options for the agent to consider when establishing new connection.
         * @returns     New connection instance on success. Instantiate from protocol factory method.
         */
        virtual std::unique_ptr<connection> start_connection(conn_preferences &prefs) = 0;
    };
}
