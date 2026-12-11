#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "konsens/ballot_leader_election.hpp"
#include "konsens/client.hpp"
#include "konsens/message.hpp"
#include "konsens/persistent_storage.hpp"
#include "konsens/ring.hpp"
#include "konsens/selection.hpp"
#include "konsens/sequence_paxos.hpp"
#include "konsens/state_machine.hpp"
#include "konsens/storage.hpp"
#include "konsens/verdict.hpp"
#include "konsens/wire.hpp"
#include "konsens/write_set.hpp"

namespace konsens {

inline constexpr std::size_t max_batch_size = 1024;

static_assert(std::is_nothrow_move_constructible_v<message> && std::is_nothrow_move_constructible_v<received>);

#ifdef NDEBUG
inline constexpr bool built_for_debugging = false;
#else
inline constexpr bool built_for_debugging = true;
#endif

inline constexpr std::uint32_t default_cluster_shutdown_resends = 3;
inline constexpr std::uint64_t default_automatic_repairs = 1;

struct node_config {
    std::uint32_t configuration_id;
    node_id pid;
    std::vector<node_id> peers;
    std::uint32_t leader_priority;
    std::uint64_t election_tick_timeout;
    std::uint64_t resend_message_tick_timeout;
    std::vector<node_id> build_from{};
    bool first_start{};
    bool sync_by_the_caller{};
    std::size_t check_threads{};
    std::uint32_t cluster_shutdown_resends{default_cluster_shutdown_resends};
    std::uint64_t automatic_repairs{default_automatic_repairs};
};

struct sync_request {
    int file_descriptor;
    std::uint64_t sync_number;
};

inline start_kind kind_of_the_start(const node_config& config, const std::optional<clean_stop_mark>& mark,
                                    const std::optional<first_start_record>& record, const meta_record& m,
                                    const std::optional<std::uint64_t>& config_first_idx)
{
    if (record && record->pid != config.pid) [[unlikely]] {
        return start_kind::retired;
    }
    if (!config_first_idx && config.configuration_id > 1) {
        if (record) [[unlikely]] {
            return start_kind::retired;
        }
        return start_kind::build;
    }
    if (mark && mark->pid == config.pid && mark->configuration_id == config.configuration_id && mark->meta == m) {
        return start_kind::clean;
    }
    if (config.first_start) {
        if (record || m.promise != ballot{}) [[unlikely]] {
            throw std::logic_error(
                "konsens: a first start needs a node storage with no first start record and a store with no promise");
        }
        return start_kind::first;
    }
    return start_kind::retired;
}

struct logical_clock {
    std::uint64_t time;
    std::uint64_t timeout;

    bool tick_and_check_timeout()
    {
        time += 1;
        if (time < timeout) {
            return false;
        }
        time = 0;
        return true;
    }
};

struct client_read {
    std::uint64_t client_id;
    std::vector<std::byte> payload;
    konsens::ballot ballot;
    std::optional<std::uint64_t> read_index;
};

struct client_write {
    std::uint64_t client_id;
    konsens::ballot ballot;
};

class [[nodiscard]] transaction {
public:
    transaction& operator+=(const transaction& other)
    {
        throw_if_another_commit(other);
        return *this;
    }

private:
    template <storage, state_machine>
    friend class node;

    transaction(const std::uint64_t* const commit_count, const std::uint64_t number)
        : commit_count_(commit_count), number_(number)
    {
    }

    void throw_if_another_commit(const transaction& other) const
    {
        if (other.commit_count_ != commit_count_ || other.number_ != number_) [[unlikely]] {
            throw std::logic_error("konsens: the transaction belongs to another node, or its commit is done");
        }
    }

    const std::uint64_t* commit_count_;
    std::uint64_t number_;
};

template <typename S>
concept storage_with_readers = storage<S> && requires(const S& s) {
    { s.open_a_reader() };
};

template <typename S>
struct reader_of {
    using type = std::monostate;
};

template <storage_with_readers S>
struct reader_of<S> {
    using type = typename decltype(std::declval<const S&>().open_a_reader())::value_type;
};

template <storage S, state_machine M>
class node {
public:
    using result = std::expected<void, std::error_code>;

    static std::expected<node, std::error_code> with(const node_config& config, S internal_storage,
                                                     konsens::node_storage own_storage, M machine,
                                                     const std::uint64_t nonce)
    {
        if (config.configuration_id == 0 || config.election_tick_timeout == 0 ||
            config.resend_message_tick_timeout == 0) [[unlikely]] {
            throw std::logic_error("konsens: configuration_id and each tick timeout must not be 0");
        }
        const auto mark = own_storage.get_clean_stop_mark();
        if (!mark) [[unlikely]] {
            return std::unexpected(mark.error());
        }
        if (*mark) {
            if (auto d = own_storage.delete_the_clean_stop_mark(); !d) [[unlikely]] {
                return std::unexpected(d.error());
            }
        }
        const auto record = own_storage.get_first_start_record();
        if (!record) [[unlikely]] {
            return std::unexpected(record.error());
        }
        const auto kind = read_the_kind_of_the_start(config, *mark, *record, internal_storage);
        if (!kind) [[unlikely]] {
            return std::unexpected(kind.error());
        }
        auto sp = sequence_paxos<S>::with(
            {config.configuration_id, config.pid, config.peers, config.build_from, *kind,
             *kind == start_kind::clean ? (*mark)->verified_idx : 0, config.sync_by_the_caller},
            std::move(internal_storage),
            nonce);
        if (!sp) [[unlikely]] {
            return std::unexpected(sp.error());
        }
        if (sp->votes()) {
            if (auto r = sp->scan_the_whole_log(); !r && !error_is_a_damage(r.error())) [[unlikely]] {
                return std::unexpected(r.error());
            }
        }
        const auto proof = own_storage.get_fault_proof();
        if (!proof) [[unlikely]] {
            return std::unexpected(proof.error());
        }
        auto promise = std::expected<ballot, std::error_code>{ballot{}};
        if (sp->votes()) {
            promise = sp->get_promise();
        }
        if (!promise) [[unlikely]] {
            return std::unexpected(promise.error());
        }
        auto ble = ballot_leader_election::with(ble_config_of(config), *promise);
        node n(config, std::move(*sp), std::move(own_storage), std::move(ble), std::move(machine), nonce);
        if (config.check_threads != 0) {
            if constexpr (storage_with_readers<S>) {
                auto pool = start_the_check_pool(config.check_threads, n.seq_paxos_.internal_storage_);
                if (!pool) [[unlikely]] {
                    return std::unexpected(pool.error());
                }
                n.pool_ = std::move(*pool);
            } else {
                throw std::logic_error("konsens: check_threads needs a storage that opens a reader per thread");
            }
        }
        n.build_started_ = n.seq_paxos_.building();
        if (const auto e = n.seq_paxos_.get_error();
            !*proof && *kind == start_kind::clean && e && error_is_a_damage(*e)) {
            static_cast<void>(n.start_the_repair());
        }
        if (n.seq_paxos_.votes()) {
            if (auto r = n.check_the_applied_state();
                !r && r.error() != make_error_code(paxos_errc::state_differs_from_log) && !error_is_a_damage(r.error()))
                [[unlikely]] {
                return std::unexpected(r.error());
            }
        }
        n.retire_after_a_fault_at_the_start(*proof);
        if (n.seq_paxos_.retired()) {
            static_cast<void>(n.ble_.take_outgoing_messages());
        }
        if (n.seq_paxos_.votes()) {
            if (auto r = n.apply_at_the_start(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
        }
        if (!*record && (*kind == start_kind::first || *kind == start_kind::clean)) {
            if (auto w = n.own_storage_.write_the_first_start_record({config.pid}); !w) [[unlikely]] {
                return std::unexpected(w.error());
            }
        }
        n.release_the_output();
        return n;
    }

    void stop()
    {
        throw_if_stopped();
        throw_if_phase_two_is_open();
        seq_paxos_.throw_if_a_write_did_not_finish();
        seq_paxos_.throw_if_a_step_is_open();
        if (faulted_ || seq_paxos_.get_error() || seq_paxos_.retired()) [[unlikely]] {
            throw std::logic_error("konsens: stop on a node after a fault, after an error of its storage or in retirement");
        }
        if (seq_paxos_.repairs() && !seq_paxos_.find_the_damaged_ranges()) [[unlikely]] {
            throw std::logic_error("konsens: stop in a repair on a store whose damage the node cannot read");
        }
        drop_held_messages_and_replies();
        reply_to_the_waiting_calls(make_error_code(client_errc::stopped));
        seq_paxos_.commit_the_open_transaction();
        seq_paxos_.sync_the_last_commit();
        release_the_held_replies_after_the_last_sync();
        const clean_stop_mark mark{seq_paxos_.get_pid(), ble_config_.configuration_id, read_the_committed_meta(),
                                   seq_paxos_.get_verified_idx()};
        if (auto w = own_storage_.write_the_clean_stop_mark(mark); !w) [[unlikely]] {
            throw sync_error(w.error(), "konsens: the node storage failed to keep the clean-stop mark");
        }
        stopped_ = true;
    }

    bool retired() const { return seq_paxos_.retired(); }

    [[nodiscard]] std::expected<transaction, std::error_code> tick()
    {
        throw_if_stopped();
        throw_if_phase_two_is_open();
        return throw_on_a_damage([&]() -> std::expected<transaction, std::error_code> {
            if (election_clock_.tick_and_check_timeout() && seq_paxos_.votes()) {
                const auto promise = seq_paxos_.get_promise();
                if (!promise) [[unlikely]] {
                    return std::unexpected(promise.error());
                }
                if (const auto leader = ble_.hb_timeout(*promise)) {
                    if (auto r = seq_paxos_.handle_leader(ballot_above_promise(*leader, *promise)); !r) [[unlikely]] {
                        return std::unexpected(r.error());
                    }
                }
            }
            if (resend_message_clock_.tick_and_check_timeout()) {
                resend_the_cluster_shutdown();
                if (seq_paxos_.repairs() && waits_for_the_operator_) {
                    return current_transaction();
                }
                if (auto r = seq_paxos_.resend_message_timeout(); !r) [[unlikely]] {
                    return std::unexpected(r.error());
                }
                if (seq_paxos_.repairs()) {
                    return current_transaction();
                }
                seq_paxos_.resend_heartbeats();
                resend_read_index_requests();
                resend_answer_ = true;
                resend_work_ = true;
            }
            return current_transaction();
        });
    }

    [[nodiscard]] std::expected<transaction, std::error_code> handle_incoming(std::vector<received> batch)
    {
        return keep_and_handle(std::move(batch));
    }

    [[nodiscard]] std::expected<transaction, std::error_code> handle_incoming(std::vector<message> batch)
    {
        return keep_and_handle(std::move(batch));
    }

    [[nodiscard]] result commit(const transaction t)
    {
        if (auto r = commit_phase_one(t); !r) [[unlikely]] {
            return r;
        }
        return commit_phase_two();
    }

    [[nodiscard]] result commit_phase_one(const transaction t)
    {
        throw_if_stopped();
        throw_if_phase_two_is_open();
        return end_the_step(t);
    }

    [[nodiscard]] result commit_phase_two()
    {
        throw_if_stopped();
        if (!phase_two_open_) [[unlikely]] {
            throw std::logic_error("konsens: commit_phase_two without commit_phase_one");
        }
        phase_two_open_ = false;
        return throw_on_a_damage([&]() -> result {
            seq_paxos_.commit_phase_two();
            tag_or_drop_the_pending_steps();
            return finish_the_step();
        });
    }

    std::optional<sync_request> take_the_sync_request()
    {
        throw_if_stopped();
        throw_if_phase_two_is_open();
        if (requested_sync_ || seq_paxos_.get_last_sync_number() <= seq_paxos_.get_synced_sync_number()) {
            return std::nullopt;
        }
        requested_sync_ = seq_paxos_.get_last_sync_number();
        return sync_request{seq_paxos_.wal_file_descriptor(), *requested_sync_};
    }

    [[nodiscard]] std::expected<transaction, std::error_code> the_log_is_synced(const std::uint64_t sync_number)
    {
        throw_if_stopped();
        throw_if_phase_two_is_open();
        throw_if_the_sync_was_not_requested(sync_number);
        requested_sync_.reset();
        return throw_on_a_damage([&]() -> std::expected<transaction, std::error_code> {
            release_the_synced_output(sync_number);
            if (auto r = seq_paxos_.the_log_is_synced(sync_number); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            return current_transaction();
        });
    }

    [[noreturn]] void throw_after_a_failed_sync(const std::uint64_t sync_number, const std::error_code e)
    {
        throw_if_stopped();
        throw_if_phase_two_is_open();
        throw_if_the_sync_was_not_requested(sync_number);
        requested_sync_.reset();
        held_steps_.clear();
        drop_held_messages_and_replies();
        seq_paxos_.the_sync_failed();
        throw sync_error(e, "konsens: the caller failed to sync the log");
    }

private:
    void throw_if_the_sync_was_not_requested(const std::uint64_t sync_number) const
    {
        if (requested_sync_ != sync_number) [[unlikely]] {
            throw std::logic_error("konsens: a report of a sync that take_the_sync_request did not give");
        }
    }

    std::vector<node_id> peers_with_held_messages() const
    {
        std::vector<node_id> peers;
        for (const auto& step : held_steps_) {
            for (const auto& m : step.messages) {
                peers.push_back(std::visit([](const auto& x) { return x.to; }, m));
            }
        }
        return peers;
    }

    void release_the_synced_output(const std::uint64_t sync_number)
    {
        const auto synced = std::ranges::find_if(
            held_steps_, [sync_number](const held_step& h) { return !h.sync_number || *h.sync_number > sync_number; });
        for (auto& h : std::ranges::subrange(held_steps_.begin(), synced)) {
            std::ranges::move(h.messages, std::back_inserter(released_messages_));
            std::ranges::move(h.replies, std::back_inserter(released_replies_));
        }
        held_steps_.erase(held_steps_.begin(), synced);
    }

    void release_the_held_replies_after_the_last_sync()
    {
        for (auto& h : std::exchange(held_steps_, {})) {
            std::ranges::move(h.replies, std::back_inserter(released_replies_));
        }
    }

    void release_the_read_replies_from(const std::size_t first)
    {
        const auto reads = std::next(client_replies_.begin(), static_cast<std::ptrdiff_t>(first));
        std::ranges::move(reads, client_replies_.end(), std::back_inserter(released_replies_));
        client_replies_.erase(reads, client_replies_.end());
    }

    result end_the_step(const transaction t)
    {
        auto ended = throw_on_a_damage([&]() -> result {
            current_transaction().throw_if_another_commit(t);
            *commit_count_ += 1;
            if (auto r = propose_before_the_step(); !r) [[unlikely]] {
                static_cast<void>(seq_paxos_.commit());
                drop_held_messages_and_replies();
                return r;
            }
            if (auto r = seq_paxos_.end_step(); !r) [[unlikely]] {
                drop_held_messages_and_replies();
                return r;
            }
            if (seq_paxos_.txn_ && seq_paxos_.votes()) {
                if (auto r = serve_clients_in_the_step(); !r) [[unlikely]] {
                    roll_back_the_step(r.error());
                    static_cast<void>(seq_paxos_.commit());
                    drop_held_messages_and_replies();
                    return r;
                }
            }
            const bool repaired = seq_paxos_.repairs();
            const auto w = seq_paxos_.commit_phase_one();
            if (!w) [[unlikely]] {
                drop_held_messages_and_replies();
                return w;
            }
            if (repaired && seq_paxos_.votes()) {
                if (auto r = vote_again_after_the_repair(); !r) [[unlikely]] {
                    drop_held_messages_and_replies();
                    return r;
                }
            }
            release_the_output_before_phase_two();
            return {};
        });
        if (ended) {
            phase_two_open_ = true;
        }
        return ended;
    }

    void release_the_output_before_phase_two()
    {
        for (auto& m : seq_paxos_.take_the_messages_before_the_sync(peers_with_held_messages())) {
            released_messages_.emplace_back(std::move(m));
        }
        std::ranges::move(replies_before_the_sync_, std::back_inserter(released_replies_));
        replies_before_the_sync_.clear();
    }

    result finish_the_step()
    {
        return throw_on_a_damage([&]() -> result {
            if (build_started_ && !seq_paxos_.building() && seq_paxos_.votes()) {
                if (auto w = own_storage_.write_the_first_start_record({seq_paxos_.get_pid()}); !w) [[unlikely]] {
                    throw sync_error(w.error(), "konsens: the node storage failed to keep the first start record");
                }
                start_the_election_after_the_build();
            }
            acknowledge_the_taken_cluster_shutdown();
            if (!seq_paxos_.votes()) {
                release_the_output();
                return {};
            }
            if (auto r = send_the_cluster_shutdown_after_its_decide(); !r) [[unlikely]] {
                drop_held_messages_and_replies();
                return r;
            }
            drop_the_reads_for_the_stop_sign();
            const auto promise = seq_paxos_.get_promise();
            if (!promise) [[unlikely]] {
                drop_held_messages_and_replies();
                return std::unexpected(promise.error());
            }
            drop_writes_of_an_old_promise(*promise);
            const auto replies_before_the_reads = client_replies_.size();
            serve_reads(*promise);
            if (sync_by_the_caller_) {
                release_the_read_replies_from(replies_before_the_reads);
            }
            release_the_output();
            return {};
        });
    }

public:
    [[nodiscard]] std::expected<transaction, std::error_code> reconfigure(const cluster_config& next)
    {
        throw_if_stopped();
        throw_if_phase_two_is_open();
        validate_next_cluster(ble_config_.configuration_id, ble_config_.pid, ble_config_.peers, next);
        auto payload = encode(next);
        if (!payload) [[unlikely]] {
            return std::unexpected(payload.error());
        }
        return append_an_entry({entry_kind::stop_sign, std::move(*payload)});
    }

    const std::optional<cluster_config>& reconfigured() const { return next_config_; }

    [[nodiscard]] std::expected<transaction, std::error_code> append(entry e)
    {
        if (entry_is_a_stop_sign(e)) [[unlikely]] {
            throw std::logic_error("konsens: a StopSign comes from reconfigure, not from append");
        }
        if (entry_is_a_cluster_shutdown(e)) [[unlikely]] {
            throw std::logic_error("konsens: a cluster shutdown comes from shutdown_cluster, not from append");
        }
        return append_an_entry(std::move(e));
    }

    [[nodiscard]] std::expected<transaction, std::error_code> shutdown_cluster()
    {
        return append_an_entry({entry_kind::cluster_shutdown});
    }

    bool shutting_down() const { return shutting_down_; }

    std::vector<node_id> peers_that_did_not_acknowledge() const
    {
        if (!sent_cluster_shutdown_) {
            return {};
        }
        return sent_cluster_shutdown_->unacknowledged;
    }

private:
    std::expected<transaction, std::error_code> append_an_entry(entry e)
    {
        throw_if_stopped();
        throw_if_phase_two_is_open();
        return throw_on_a_damage([&]() -> std::expected<transaction, std::error_code> {
            if (auto r = seq_paxos_.refuse_if_retired(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = seq_paxos_.refuse_if_repairing(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = refuse_if_reconfiguring(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = refuse_if_the_cluster_shuts_down(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (entry_is_done(e)) [[unlikely]] {
                throw std::logic_error("konsens: only the leader appends a done record");
            }
            if (entry_ends_the_appends_of_the_leader(e) && seq_paxos_.get_state().first == role::leader &&
                holds_a_request_in_work()) [[unlikely]] {
                return std::unexpected(make_error_code(client_errc::retry));
            }
            if (auto r = seq_paxos_.append(std::move(e)); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            return current_transaction();
        });
    }

public:
    [[nodiscard]] std::expected<transaction, std::error_code> register_client(const std::uint64_t client_id)
    {
        throw_if_stopped();
        throw_if_phase_two_is_open();
        return throw_on_a_damage([&]() -> std::expected<transaction, std::error_code> {
            if (auto r = seq_paxos_.refuse_if_retired(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = seq_paxos_.refuse_if_building(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = seq_paxos_.refuse_if_repairing(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = refuse_if_reconfiguring(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = refuse_if_the_cluster_shuts_down(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = propose_a_request({entry_kind::register_client, {}, 0, 0, client_id, seq_paxos_.get_pid()}); !r)
                [[unlikely]] {
                return std::unexpected(r.error());
            }
            registrations_.insert(client_id);
            return current_transaction();
        });
    }

    [[nodiscard]] std::expected<transaction, std::error_code> client_request(const std::uint64_t client_id,
                                                                             const std::uint64_t session,
                                                                             const std::uint64_t request_number,
                                                                             std::vector<std::byte> payload)
    {
        throw_if_stopped();
        throw_if_phase_two_is_open();
        return throw_on_a_damage([&]() -> std::expected<transaction, std::error_code> {
            if (auto r = seq_paxos_.refuse_if_retired(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = seq_paxos_.refuse_if_building(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = seq_paxos_.refuse_if_repairing(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = refuse_if_reconfiguring(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = refuse_if_the_cluster_shuts_down(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (request_number == 0) [[unlikely]] {
                throw std::logic_error("konsens: a request number starts at 1");
            }
            const auto promise = seq_paxos_.get_promise();
            if (!promise) [[unlikely]] {
                return std::unexpected(promise.error());
            }
            if (auto r = propose_a_request({entry_kind::client_request, std::move(payload), session, request_number}); !r)
                [[unlikely]] {
                return std::unexpected(r.error());
            }
            requests_.insert_or_assign({session, request_number}, client_write{client_id, *promise});
            return current_transaction();
        });
    }

    [[nodiscard]] std::expected<transaction, std::error_code> client_query(const std::uint64_t client_id,
                                                                           std::vector<std::byte> payload)
    {
        throw_if_stopped();
        throw_if_phase_two_is_open();
        return throw_on_a_damage([&]() -> std::expected<transaction, std::error_code> {
            if (auto r = seq_paxos_.refuse_if_retired(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = seq_paxos_.refuse_if_building(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = seq_paxos_.refuse_if_repairing(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = refuse_if_reconfiguring(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            const auto read = last_read_ + 1;
            if (auto r = seq_paxos_.start_read(read); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            const auto promise = seq_paxos_.get_promise();
            if (!promise) [[unlikely]] {
                return std::unexpected(promise.error());
            }
            last_read_ = read;
            reads_.emplace(read, client_read{client_id, std::move(payload), *promise, std::nullopt});
            return current_transaction();
        });
    }

    [[nodiscard]] std::expected<transaction, std::error_code> expire_session(const std::uint64_t client_id,
                                                                             const std::uint64_t session)
    {
        throw_if_stopped();
        throw_if_phase_two_is_open();
        return throw_on_a_damage([&]() -> std::expected<transaction, std::error_code> {
            if (auto r = seq_paxos_.refuse_if_retired(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = seq_paxos_.refuse_if_building(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = seq_paxos_.refuse_if_repairing(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = refuse_if_reconfiguring(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (auto r = refuse_if_the_cluster_shuts_down(); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            if (!read_the_newest_state([session](const auto& t) { return t.find_session(session); })) [[unlikely]] {
                return std::unexpected(make_error_code(client_errc::session_expired));
            }
            const auto applied_idx = read_the_newest_state([](const auto& t) { return t.get_meta(); }).applied_idx;
            const entry expiry{entry_kind::expire_session, {}, session};
            const auto undecided = holds_the_request(applied_idx, expiry);
            if (!undecided) [[unlikely]] {
                return std::unexpected(undecided.error());
            }
            if (!*undecided && !std::ranges::contains(waiting_, expiry)) {
                if (auto r = propose_a_request(expiry); !r) [[unlikely]] {
                    return std::unexpected(r.error());
                }
            }
            expirations_.insert_or_assign(session, client_id);
            return current_transaction();
        });
    }

    node(node&&) noexcept = default;
    node& operator=(node&&) noexcept = default;
    ~node() = default;

    std::vector<client_reply> take_client_replies() { return std::exchange(released_replies_, {}); }

    std::vector<message> take_outgoing_messages() { return std::exchange(released_messages_, {}); }

    std::vector<fault_proof> take_log_records() { return std::exchange(released_log_records_, {}); }

    std::expected<std::vector<entry>, std::error_code> read_decided_suffix(std::uint64_t from_idx) const
    {
        return seq_paxos_.read_decided_suffix(from_idx);
    }

    const sequence_paxos<S>& get_sequence_paxos() const { return seq_paxos_; }
    bool waits_for_the_operator() const { return waits_for_the_operator_; }

    result allow_one_more_repair()
    {
        throw_if_stopped();
        if (!seq_paxos_.repairs() || !waits_for_the_operator_) [[unlikely]] {
            throw std::logic_error(
                "konsens: allow_one_more_repair needs a node that waits for the operator in a repair");
        }
        const auto ranges = seq_paxos_.find_the_damaged_ranges();
        if (!ranges || ranges->empty()) [[unlikely]] {
            return std::unexpected(make_error_code(paxos_errc::inconsistent_storage));
        }
        waits_for_the_operator_ = false;
        if (!run_a_counted_repair(*ranges, 0)) [[unlikely]] {
            return std::unexpected(make_error_code(paxos_errc::inconsistent_storage));
        }
        return {};
    }
    std::expected<std::optional<fault_proof>, std::error_code> get_fault_proof() const
    {
        return own_storage_.get_fault_proof();
    }
    const ballot_leader_election& get_ballot_leader_election() const { return ble_; }
    const M& get_state_machine() const { return machine_; }
    const std::optional<konsens::selection>& get_selection() const { return selection_; }
    const std::optional<refused>& get_refusal() const { return refusal_; }
    std::vector<std::uint64_t> get_own_result_indexes() const
    {
        std::vector<std::uint64_t> indexes;
        for (const auto& o : own_) {
            indexes.push_back(o.first);
        }
        return indexes;
    }
    std::uint64_t get_applied_idx() const
    {
        return read_the_newest_state([](const auto& t) { return t.get_meta(); }).applied_idx;
    }
    std::optional<session_record> find_client_session(const std::uint64_t session) const
    {
        return read_the_newest_state([session](const auto& t) { return t.find_session(session); });
    }

    [[nodiscard]] std::expected<transaction, std::error_code> reconnected(const node_id pid)
    {
        throw_if_stopped();
        throw_if_phase_two_is_open();
        return throw_on_a_damage([&]() -> std::expected<transaction, std::error_code> {
            if (auto r = seq_paxos_.reconnected(pid); !r) [[unlikely]] {
                return std::unexpected(r.error());
            }
            const auto& taken = seq_paxos_.get_leader_state().taken;
            if (seq_paxos_.get_state() == std::pair{role::leader, phase::prepare} && taken &&
                tasks_ballot_ == seq_paxos_.get_leader_state().n_leader) {
                if (auto r = send_the_tasks(*taken, pid); !r) [[unlikely]] {
                    return std::unexpected(r.error());
                }
            }
            return current_transaction();
        });
    }

private:
    template <typename T>
    std::vector<T>& batch_of()
    {
        if constexpr (std::is_same_v<T, received>) {
            return received_batch_;
        } else {
            return message_batch_;
        }
    }

    void throw_if_batch_exceeds_max_batch_size(const std::size_t count) const
    {
        if (count > max_batch_size - received_batch_.size() - message_batch_.size()) [[unlikely]] {
            throw std::logic_error("konsens: more messages than max_batch_size wait for a commit");
        }
    }

    template <typename T>
    std::expected<transaction, std::error_code> keep_and_handle(std::vector<T> batch)
    {
        throw_if_stopped();
        throw_if_phase_two_is_open();
        return throw_on_a_damage([&]() -> std::expected<transaction, std::error_code> {
            throw_if_batch_exceeds_max_batch_size(batch.size());
            auto& held = batch_of<T>();
            const auto first = held.size();
            held.insert(held.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
            for (const auto& m : std::span(held).subspan(first)) {
                if (auto r = handle_one(m); !r) [[unlikely]] {
                    return std::unexpected(r.error());
                }
            }
            return current_transaction();
        });
    }

    transaction current_transaction() const
    {
        if (!commit_count_) [[unlikely]] {
            throw std::logic_error("konsens: the node was moved from");
        }
        return {commit_count_.get(), *commit_count_};
    }

    void throw_if_stopped() const
    {
        if (stopped_) [[unlikely]] {
            throw std::logic_error("konsens: a call of a node after its stop");
        }
    }

    void throw_if_phase_two_is_open() const
    {
        if (phase_two_open_) [[unlikely]] {
            throw std::logic_error("konsens: a call of a node between commit_phase_one and commit_phase_two");
        }
    }

    static std::expected<start_kind, std::error_code> read_the_kind_of_the_start(
        const node_config& config, const std::optional<clean_stop_mark>& mark,
        const std::optional<first_start_record>& record, const S& internal_storage)
    {
        const auto t = internal_storage.begin_read_only();
        if (!t) [[unlikely]] {
            return std::unexpected(t.error());
        }
        const auto m = t->get_meta();
        if (!m) [[unlikely]] {
            if (error_is_a_damage(m.error())) {
                return start_kind::retired;
            }
            return std::unexpected(m.error());
        }
        const auto first = t->get_config_first_idx();
        if (!first) [[unlikely]] {
            if (error_is_a_damage(first.error())) {
                return start_kind::retired;
            }
            return std::unexpected(first.error());
        }
        return kind_of_the_start(config, mark, record, *m, *first);
    }

    void reply_to_the_waiting_calls(const std::error_code e)
    {
        const auto reply = std::unexpected(e);
        for (const auto client_id : std::exchange(registrations_, {})) {
            released_replies_.push_back({client_id, 0, reply});
        }
        for (const auto& [request, w] : std::exchange(requests_, {})) {
            released_replies_.push_back({w.client_id, request.first, reply, request.second});
        }
        for (const auto& [session, client_id] : std::exchange(expirations_, {})) {
            released_replies_.push_back({client_id, session, reply});
        }
        for (const auto& [read, r] : std::exchange(reads_, {})) {
            released_replies_.push_back({r.client_id, 0, reply});
        }
    }

    result handle_one(const received& r)
    {
        return std::visit([this, &r](const auto& body) { return this->handle(r.from, r.to, *body); }, r.msg);
    }

    result handle_one(const message& m)
    {
        return std::visit(
            [this](const auto& outer) -> result {
                return std::visit([this, &outer](const auto& msg) { return this->handle(outer.from, outer.to, msg); },
                                  outer.msg);
            },
            m);
    }

    struct sent_cluster_shutdown {
        ballot n;
        std::uint64_t decided_idx;
        std::vector<node_id> unacknowledged;
        std::uint32_t resends;
    };

    struct held_output {
        std::vector<message> messages;
        std::vector<client_reply> replies;
        std::vector<fault_proof> log_records;
        std::vector<received> received_batch;
        std::vector<message> message_batch;
    };

    held_output take_held_output()
    {
        held_output out;
        for (auto& m : seq_paxos_.take_outgoing_messages()) {
            out.messages.emplace_back(std::move(m));
        }
        for (auto& m : ble_.take_outgoing_messages()) {
            out.messages.emplace_back(std::move(m));
        }
        std::ranges::move(execute_verify_outgoing_, std::back_inserter(out.messages));
        execute_verify_outgoing_.clear();
        std::ranges::move(cluster_shutdown_outgoing_, std::back_inserter(out.messages));
        cluster_shutdown_outgoing_.clear();
        out.replies = std::exchange(replies_before_the_sync_, {});
        std::ranges::move(client_replies_, std::back_inserter(out.replies));
        client_replies_.clear();
        out.log_records = std::exchange(log_records_, {});
        out.received_batch = std::exchange(received_batch_, {});
        out.message_batch = std::exchange(message_batch_, {});
        return out;
    }

    void release_the_output()
    {
        if (!sync_by_the_caller_) {
            release(take_held_output());
            return;
        }
        hold_the_output_until_its_sync();
    }

    struct held_step {
        std::optional<std::uint64_t> sync_number;
        std::vector<message> messages;
        std::vector<client_reply> replies;
    };

    void tag_or_drop_the_pending_steps()
    {
        if (seq_paxos_.the_transaction_holds_ended_steps()) {
            return;
        }
        const auto pending = [](const held_step& h) { return !h.sync_number; };
        if (seq_paxos_.get_error()) [[unlikely]] {
            std::erase_if(held_steps_, pending);
            return;
        }
        for (auto& h : held_steps_ | std::views::filter(pending)) {
            h.sync_number = seq_paxos_.get_last_sync_number();
        }
        release_the_synced_output(seq_paxos_.get_synced_sync_number());
    }

    void roll_back_the_step(const std::error_code cause)
    {
        if (seq_paxos_.the_transaction_holds_ended_steps()) [[unlikely]] {
            static_cast<void>(seq_paxos_.stop_voting(cause));
            return;
        }
        seq_paxos_.roll_back_the_transaction();
    }

    void hold_the_output_until_its_sync()
    {
        tag_or_drop_the_pending_steps();
        for (auto& m : ble_.take_outgoing_messages()) {
            released_messages_.emplace_back(std::move(m));
        }
        std::ranges::move(replies_before_the_sync_, std::back_inserter(released_replies_));
        replies_before_the_sync_.clear();
        std::ranges::move(log_records_, std::back_inserter(released_log_records_));
        log_records_.clear();
        received_batch_.clear();
        message_batch_.clear();
        held_step step{seq_paxos_.the_transaction_holds_ended_steps()
                           ? std::nullopt
                           : std::optional{seq_paxos_.get_last_sync_number()},
                       {},
                       std::exchange(client_replies_, {})};
        for (auto& m : seq_paxos_.take_outgoing_messages()) {
            step.messages.emplace_back(std::move(m));
        }
        std::ranges::move(execute_verify_outgoing_, std::back_inserter(released_messages_));
        execute_verify_outgoing_.clear();
        std::ranges::move(cluster_shutdown_outgoing_, std::back_inserter(released_messages_));
        cluster_shutdown_outgoing_.clear();
        if (held_steps_.empty() && step.sync_number && *step.sync_number <= seq_paxos_.get_synced_sync_number()) {
            std::ranges::move(step.messages, std::back_inserter(released_messages_));
            std::ranges::move(step.replies, std::back_inserter(released_replies_));
            return;
        }
        if (!step.messages.empty() || !step.replies.empty()) {
            held_steps_.push_back(std::move(step));
        }
    }

    void release(held_output&& out)
    {
        std::ranges::move(out.messages, std::back_inserter(released_messages_));
        std::ranges::move(out.replies, std::back_inserter(released_replies_));
        std::ranges::move(out.log_records, std::back_inserter(released_log_records_));
    }

    void drop_held_messages_and_replies()
    {
        tag_or_drop_the_pending_steps();
        static_cast<void>(seq_paxos_.take_outgoing_messages());
        static_cast<void>(ble_.take_outgoing_messages());
        execute_verify_outgoing_.clear();
        cluster_shutdown_outgoing_.clear();
        client_replies_.clear();
        replies_before_the_sync_.clear();
        log_records_.clear();
        received_batch_.clear();
        message_batch_.clear();
    }

    template <typename T>
    result handle(node_id from, node_id to, const T& msg)
    {
        if constexpr (std::is_same_v<T, answer> || std::is_same_v<T, try_again> || std::is_same_v<T, refused> ||
                      std::is_same_v<T, work>) {
            if (to != seq_paxos_.get_pid() || !std::ranges::contains(seq_paxos_.peers_, from) ||
                seq_paxos_.building() || seq_paxos_.retired() || seq_paxos_.repairs()) [[unlikely]] {
                return {};
            }
            if constexpr (std::is_same_v<T, answer>) {
                answers_in_.emplace_back(from, msg);
            } else if constexpr (std::is_same_v<T, try_again>) {
                try_agains_in_.emplace_back(from, msg);
            } else if constexpr (std::is_same_v<T, work>) {
                works_in_.emplace_back(from, msg);
            } else {
                refusals_in_.emplace_back(from, msg);
            }
            return {};
        } else if constexpr (requires { paxos_msg{std::in_place_type<T>, msg}; }) {
            return seq_paxos_.handle(from, to, msg);
        } else if constexpr (std::is_same_v<T, cluster_shutdown>) {
            take_the_cluster_shutdown(from, to, msg);
            return {};
        } else if constexpr (std::is_same_v<T, cluster_shutdown_ack>) {
            count_the_acknowledgement(from, to, msg);
            return {};
        } else {
            if (seq_paxos_.building() || seq_paxos_.retired() || seq_paxos_.repairs()) {
                return {};
            }
            ble_.handle(ble_message{from, to, heartbeat_msg{std::in_place_type<T>, msg}});
            return {};
        }
    }

    void take_the_cluster_shutdown(const node_id from, const node_id to, const cluster_shutdown& msg)
    {
        if (to != seq_paxos_.get_pid() || !std::ranges::contains(seq_paxos_.peers_, from) || seq_paxos_.building() ||
            seq_paxos_.retired() || seq_paxos_.get_error()) {
            return;
        }
        const auto promise = seq_paxos_.get_promise();
        if (!promise) [[unlikely]] {
            return;
        }
        if (seq_paxos_.repairs() ? msg.n < *promise : msg.n != *promise) {
            return;
        }
        taken_cluster_shutdown_ = {from, msg.n};
    }

    void count_the_acknowledgement(const node_id from, const node_id to, const cluster_shutdown_ack& ack)
    {
        if (to != seq_paxos_.get_pid() || !sent_cluster_shutdown_ || ack.n != sent_cluster_shutdown_->n) {
            return;
        }
        std::erase(sent_cluster_shutdown_->unacknowledged, from);
        if (sent_cluster_shutdown_->unacknowledged.empty()) {
            shutting_down_ = true;
        }
    }

    void acknowledge_the_taken_cluster_shutdown()
    {
        const auto taken = std::exchange(taken_cluster_shutdown_, std::nullopt);
        if (!taken || seq_paxos_.get_error() || seq_paxos_.retired()) {
            return;
        }
        if (seq_paxos_.repairs() && !seq_paxos_.find_the_damaged_ranges()) [[unlikely]] {
            return;
        }
        cluster_shutdown_outgoing_.emplace_back(
            shutdown_message{seq_paxos_.get_pid(), taken->first, cluster_shutdown_ack{taken->second}});
        shutting_down_ = true;
    }

    void send_the_cluster_shutdown_to_the_unacknowledged_peers()
    {
        for (const auto peer : sent_cluster_shutdown_->unacknowledged) {
            cluster_shutdown_outgoing_.emplace_back(
                shutdown_message{seq_paxos_.get_pid(), peer,
                                 cluster_shutdown{sent_cluster_shutdown_->n, sent_cluster_shutdown_->decided_idx}});
        }
    }

    result send_the_cluster_shutdown_after_its_decide()
    {
        const auto& leader = seq_paxos_.get_leader_state();
        if (sent_cluster_shutdown_ || seq_paxos_.get_state() != std::pair{role::leader, phase::accept} ||
            !leader.accepted_cluster_shutdown_idx) {
            return {};
        }
        const auto decided = seq_paxos_.get_decided_idx();
        if (!decided) [[unlikely]] {
            return std::unexpected(decided.error());
        }
        if (*decided < *leader.accepted_cluster_shutdown_idx) {
            return {};
        }
        sent_cluster_shutdown_ = sent_cluster_shutdown{leader.n_leader, *decided, seq_paxos_.peers_, 0};
        send_the_cluster_shutdown_to_the_unacknowledged_peers();
        shutting_down_ = sent_cluster_shutdown_->unacknowledged.empty();
        return {};
    }

    void resend_the_cluster_shutdown()
    {
        if (!sent_cluster_shutdown_ || shutting_down_) {
            return;
        }
        if (sent_cluster_shutdown_->resends == cluster_shutdown_resends_) {
            shutting_down_ = true;
            return;
        }
        sent_cluster_shutdown_->resends += 1;
        send_the_cluster_shutdown_to_the_unacknowledged_peers();
    }

    using base_write_set = write_set<typename S::transaction>;

    node(const node_config& config, sequence_paxos<S> seq_paxos, konsens::node_storage own_storage,
         ballot_leader_election ble, M machine, const std::uint64_t nonce)
        : seq_paxos_(std::move(seq_paxos)), own_storage_(std::move(own_storage)), ble_(std::move(ble)),
          ble_config_(ble_config_of(config)), election_clock_{0, config.election_tick_timeout},
          resend_message_clock_{0, config.resend_message_tick_timeout}, machine_(std::move(machine)), nonce_(nonce),
          sync_by_the_caller_(config.sync_by_the_caller), cluster_shutdown_resends_(config.cluster_shutdown_resends),
          automatic_repairs_(config.automatic_repairs)
    {
        nodes_ = config.peers;
        nodes_.push_back(config.pid);
        std::ranges::sort(nodes_);
    }

    template <typename T>
    static T read_or_throw(std::expected<T, std::error_code> r)
    {
        if (!r) [[unlikely]] {
            throw read_error(r.error(), "konsens: the storage failed to read the state");
        }
        return std::move(*r);
    }

    static void write_or_throw(const std::expected<void, std::error_code>& written)
    {
        if (!written) [[unlikely]] {
            throw write_error(written.error(), "konsens: the storage failed to write the state");
        }
    }

    template <typename Read>
    auto read_the_newest_state(const Read read) const
    {
        if (seq_paxos_.txn_) {
            return read_or_throw(read(*seq_paxos_.txn_));
        }
        return read_or_throw(read(read_or_throw(seq_paxos_.internal_storage_.begin_read_only())));
    }

    meta_record read_the_committed_meta() const
    {
        return read_or_throw(read_or_throw(seq_paxos_.internal_storage_.begin_read_only()).get_meta());
    }

    base_write_set begin_an_empty_write_set()
    {
        return base_write_set{*seq_paxos_.txn_};
    }

    result check_the_applied_state()
    {
        const auto m = read_the_committed_meta();
        return seq_paxos_.check_applied_chain_hash(m.applied_idx, m.applied_chain_hash);
    }

    static ble_config ble_config_of(const node_config& config)
    {
        return {config.configuration_id, config.pid, config.peers, config.leader_priority};
    }

    void retire_after_a_fault_at_the_start(const std::optional<fault_proof>& proof)
    {
        const auto e = seq_paxos_.get_error();
        if (e == make_error_code(storage_errc::missing_meta_record)) [[unlikely]] {
            waits_for_the_operator_ = true;
        }
        if (proof || (e && error_is_a_damage(*e))) [[unlikely]] {
            seq_paxos_.retired_ = true;
        }
    }

    std::uint64_t index_of_the_damage() const
    {
        const auto fault = seq_paxos_.get_hardware_fault();
        if (seq_paxos_.get_error() != make_error_code(paxos_errc::hardware_fault) || !fault) {
            return 0;
        }
        return fault->index;
    }

    template <typename Step>
    auto throw_on_a_damage(const Step step) -> decltype(step())
    {
        auto r = step();
        const auto e = seq_paxos_.get_error();
        if (e && error_is_a_damage(*e) && !waits_for_the_operator_ && !seq_paxos_.retired()) [[unlikely]] {
            if (start_the_repair()) {
                if constexpr (std::is_same_v<decltype(step()), result>) {
                    return result{};
                } else {
                    return current_transaction();
                }
            }
            const auto fault = seq_paxos_.get_hardware_fault();
            const bool known = *e == make_error_code(paxos_errc::hardware_fault) && fault;
            write_the_proof_and_throw({proof_kind::damage, index_of_the_damage(), seq_paxos_.mark_.promise,
                                       0, 0, known ? fault->chain : chain_hash{},
                                       known ? fault->other_chain : chain_hash{}},
                                      *e, "konsens: a step found a damage of the own log");
        }
        return r;
    }

    bool start_the_repair()
    {
        const auto ranges = seq_paxos_.find_the_damaged_ranges();
        if (!ranges || ranges->empty()) {
            return false;
        }
        const auto count = own_storage_.get_repair_count();
        if (!count) [[unlikely]] {
            return false;
        }
        drop_held_messages_and_replies();
        drop_the_client_rounds();
        reply_to_the_waiting_calls(make_error_code(client_errc::repairing));
        if (*count >= automatic_repairs_) {
            seq_paxos_.wait_for_the_repair(*ranges);
            static_cast<void>(seq_paxos_.take_outgoing_messages());
            waits_for_the_operator_ = true;
            return true;
        }
        return run_a_counted_repair(*ranges, *count);
    }

    bool run_a_counted_repair(const std::span<const index_range> ranges, const std::uint64_t count)
    {
        if (auto w = own_storage_.write_the_repair_count(count + 1); !w) [[unlikely]] {
            throw sync_error(w.error(), "konsens: the node storage failed to keep the count of repairs");
        }
        const auto left = seq_paxos_.repair_locally(ranges);
        if (!left) [[unlikely]] {
            return false;
        }
        if (!left->empty()) {
            seq_paxos_.wait_for_the_repair(*left);
            release_the_output();
            return true;
        }
        if (auto r = seq_paxos_.vote_again(); !r) [[unlikely]] {
            return false;
        }
        return vote_again_after_the_repair().has_value();
    }

    void drop_the_client_rounds()
    {
        selection_.reset();
        answers_in_.clear();
        try_agains_in_.clear();
        refusals_in_.clear();
        works_in_.clear();
        tasks_ballot_.reset();
        resend_work_ = false;
        refusal_.reset();
        execute_verify_outgoing_.clear();
        waiting_.clear();
        resend_answer_ = false;
    }

    result vote_again_after_the_repair()
    {
        const auto log_len = seq_paxos_.get_accepted_idx();
        if (!log_len) [[unlikely]] {
            return std::unexpected(log_len.error());
        }
        own_.erase(own_.lower_bound(*log_len), own_.end());
        const auto promise = seq_paxos_.get_promise();
        if (!promise) [[unlikely]] {
            return std::unexpected(promise.error());
        }
        ble_ = ballot_leader_election::with(ble_config_, *promise);
        if (auto r = check_the_applied_state(); !r && r.error() != make_error_code(paxos_errc::state_differs_from_log))
            [[unlikely]] {
            return r;
        }
        return apply_at_the_start();
    }

    [[noreturn]] void write_the_proof_and_throw(const fault_proof& proof, const std::error_code e,
                                                const char* const what)
    {
        faulted_ = true;
        if (auto w = own_storage_.write_the_proof(proof); !w) [[unlikely]] {
            throw sync_error(w.error(), "konsens: the node storage failed to keep the proof of a fault");
        }
        throw node_fault(e, what);
    }

    void start_the_election_after_the_build()
    {
        build_started_ = false;
        ble_ = ballot_leader_election::with(ble_config_, ballot{});
    }

    ballot ballot_above_promise(const ballot elected, const ballot promise) const
    {
        if (elected.pid != seq_paxos_.get_pid() || elected > promise || seq_paxos_.get_state().first == role::leader) {
            return elected;
        }
        return {elected.config_id, promise.n + 1, elected.priority, elected.pid};
    }

    result serve_clients_in_the_step()
    {
        if (auto r = apply_the_done_records(); !r) [[unlikely]] {
            return r;
        }
        return execute_verify();
    }

    result apply_at_the_start()
    {
        if (auto r = seq_paxos_.begin_step(); !r) [[unlikely]] {
            return r;
        }
        if (auto r = read_the_applied_stop_sign(); !r) [[unlikely]] {
            roll_back_the_step(r.error());
            return r;
        }
        if (auto r = apply_the_done_records(); !r) [[unlikely]] {
            roll_back_the_step(r.error());
            return std::unexpected(r.error());
        }
        if (auto r = seq_paxos_.commit(); !r) [[unlikely]] {
            return r;
        }
        return finish_the_step();
    }

    result read_the_applied_stop_sign()
    {
        const auto m = seq_paxos_.read_meta();
        if (!m) [[unlikely]] {
            return seq_paxos_.stop_voting(m.error());
        }
        const auto last = sequence_paxos<S>::read_range(
            *seq_paxos_.txn_, m->applied_idx - std::min(m->applied_idx, std::uint64_t{1}), m->applied_idx);
        if (!last) [[unlikely]] {
            return seq_paxos_.stop_voting(last.error());
        }
        if (!last->empty() && entry_is_a_stop_sign(last->front()) && m->applied_idx > seq_paxos_.get_config_first_idx())
            [[unlikely]] {
            next_config_ = read_the_next_configuration(last->front());
        }
        return {};
    }

    void serve_reads(const ballot promise)
    {
        index_reads();
        drop_reads_of_an_old_promise(promise);
        answer_indexed_reads();
    }

    struct own_result {
        entry request;
        request_result result;
        std::vector<std::byte> bytes;
        std::uint32_t crc;
    };

    struct done_log {
        std::uint64_t applied_idx;
        std::span<const entry> done;
        std::shared_ptr<const void> owner;

        std::uint64_t log_len() const { return applied_idx + done.size(); }
    };

    struct check_job {
        const node* checker;
        done_log log;
        std::uint64_t loop_applied_idx;
        std::span<const std::uint64_t> indexes;
        std::span<const std::span<const std::byte>> owns;
    };

    struct check_answer {
        std::vector<std::optional<refusal_reason>> reasons;
        std::exception_ptr fault;
        std::optional<std::error_code> read_failure;
    };

    struct check_thread {
        ring jobs;
        typename reader_of<S>::type reader;
        const check_job* job{};
        check_answer answer;
        std::jthread thread;
    };

    static constexpr std::uint64_t stop_job = std::numeric_limits<std::uint64_t>::max();
    static constexpr unsigned jobs_in_flight_per_thread = 2;

    struct check_pool {
        ring answers;
        std::vector<std::unique_ptr<check_thread>> threads;

        explicit check_pool(ring a) noexcept : answers{std::move(a)} {}
        check_pool(const check_pool&) = delete;
        check_pool& operator=(const check_pool&) = delete;

        ~check_pool()
        {
            for (auto& t : threads) {
                if (!answers.msg_ring(t->jobs, stop_job)) [[unlikely]] {
                    std::terminate();
                }
            }
        }
    };

    template <typename T>
    static T value_or_throw(std::expected<T, std::error_code> r, const char* const what)
    {
        if (!r) [[unlikely]] {
            throw ring_error(r.error(), what);
        }
        return std::move(*r);
    }

    static void throw_if_the_ring_failed(const std::expected<void, std::error_code>& r, const char* const what)
    {
        if (!r) [[unlikely]] {
            throw ring_error(r.error(), what);
        }
    }

    static std::expected<std::unique_ptr<check_pool>, std::error_code>
    start_the_check_pool(const std::size_t count, const S& storage)
    {
        auto answers = ring::with(static_cast<unsigned>(count));
        if (!answers) [[unlikely]] {
            return std::unexpected(answers.error());
        }
        auto pool = std::make_unique<check_pool>(std::move(*answers));
        for (std::size_t i = 0; i < count; ++i) {
            auto jobs = ring::with(jobs_in_flight_per_thread);
            if (!jobs) [[unlikely]] {
                return std::unexpected(jobs.error());
            }
            auto reader = storage.open_a_reader();
            if (!reader) [[unlikely]] {
                return std::unexpected(reader.error());
            }
            pool->threads.push_back(std::make_unique<check_thread>(std::move(*jobs), std::move(*reader)));
            auto& t = *pool->threads.back();
            t.thread = std::jthread(serve_check_jobs, std::ref(t), std::cref(pool->answers));
        }
        return pool;
    }

    static void serve_check_jobs(check_thread& t, const ring& answers)
    {
        for (;;) {
            const auto id = value_or_throw(t.jobs.wait_cqe(), "konsens: a check thread failed to wait for a job");
            if (id == stop_job) {
                return;
            }
            t.answer = t.job->checker->run_the_check_job(*t.job, t.reader);
            throw_if_the_ring_failed(t.jobs.msg_ring(answers, id), "konsens: a check thread failed to answer");
        }
    }

    check_answer run_the_check_job(const check_job& j, const typename reader_of<S>::type& r) const
    {
        check_answer a;
        a.reasons.resize(j.indexes.size());
        try {
            auto t = r.begin_read_only();
            if (!t) [[unlikely]] {
                a.read_failure = t.error();
                return a;
            }
            const auto m = t->get_meta();
            if (!m) [[unlikely]] {
                a.read_failure = m.error();
                return a;
            }
            if (m->applied_idx < j.log.applied_idx || m->applied_idx > j.loop_applied_idx) [[unlikely]] {
                throw std::logic_error("konsens: a check thread reads an applied index outside the step");
            }
            write_set<typename S::read_only_transaction> base{*t};
            judge_a_range(j, m->applied_idx, base, a);
        } catch (...) {
            a.fault = std::current_exception();
        }
        return a;
    }

    template <typename W>
    void judge_a_range(const check_job& j, const std::uint64_t base_applied_idx, W& base, check_answer& a) const
    {
        auto below = base_applied_idx + 1;
        for (std::size_t i = 0; i < j.indexes.size(); ++i) {
            const auto k = j.indexes[i];
            write_the_done_results(j.log, below, k, base);
            below = k;
            const done_log b{j.log.applied_idx, j.log.done.first(k - 1 - j.log.applied_idx), j.log.owner};
            a.reasons[i] = judge_the_done_record(b, j.log.done[k - 1 - j.log.applied_idx], j.owns[i], base);
            if (a.reasons[i]) {
                return;
            }
        }
    }

    result propose_a_request(entry e)
    {
        if (seq_paxos_.get_state() == std::pair{role::leader, phase::accept}) {
            waiting_.push_back(std::move(e));
            return {};
        }
        return seq_paxos_.append(std::move(e));
    }

    result refuse_if_reconfiguring() const
    {
        if (next_config_ || seq_paxos_.holds_a_stop_sign() || std::ranges::any_of(waiting_, entry_is_a_stop_sign) ||
            std::ranges::any_of(tasks_, [](const auto& t) { return entry_is_a_stop_sign(t.second); })) [[unlikely]] {
            return std::unexpected(make_error_code(client_errc::reconfiguring));
        }
        return {};
    }

    result refuse_if_the_cluster_shuts_down() const
    {
        if (shutting_down_ || sent_cluster_shutdown_ || seq_paxos_.holds_a_cluster_shutdown() ||
            std::ranges::any_of(tasks_, [](const auto& t) { return entry_is_a_cluster_shutdown(t.second); }))
            [[unlikely]] {
            return std::unexpected(make_error_code(client_errc::stopped));
        }
        return {};
    }

    void drop_the_reads_for_the_stop_sign()
    {
        if (!refuse_if_reconfiguring()) [[unlikely]] {
            std::erase_if(reads_, [this](const auto& r) {
                if (r.second.read_index) {
                    return false;
                }
                client_replies_.push_back(
                    {r.second.client_id, 0, std::unexpected(make_error_code(client_errc::reconfiguring))});
                return true;
            });
        }
    }

    bool holds_a_request_in_work() const
    {
        return std::ranges::any_of(waiting_, entry_is_a_request) ||
               std::ranges::any_of(seq_paxos_.buffered_proposals_, entry_is_a_request) ||
               std::ranges::any_of(tasks_, [](const auto& t) { return entry_is_a_request(t.second); });
    }

    std::expected<bool, std::error_code> holds_the_request(const std::uint64_t from_idx, const entry& e)
    {
        const auto same = [&e](const entry& x) { return request_of(x) == e; };
        if (std::ranges::any_of(waiting_, same) || std::ranges::any_of(seq_paxos_.buffered_proposals_, same) ||
            std::ranges::any_of(tasks_, [&same](const auto& t) { return same(t.second); })) {
            return true;
        }
        if (auto r = seq_paxos_.begin_step(); !r) [[unlikely]] {
            return std::unexpected(r.error());
        }
        const auto m = seq_paxos_.read_meta();
        if (!m) [[unlikely]] {
            return seq_paxos_.stop_voting(m.error());
        }
        const auto log = seq_paxos_.read_the_open_log(from_idx, m->log_len);
        if (!log) [[unlikely]] {
            return seq_paxos_.stop_voting(log.error());
        }
        return std::ranges::any_of(log->entries, same);
    }

    result check_the_done_records()
    {
        if (!seq_paxos_.votes() || seq_paxos_.get_state().second != phase::accept) {
            return {};
        }
        if (auto r = seq_paxos_.begin_step(); !r) [[unlikely]] {
            return r;
        }
        const auto m = seq_paxos_.read_meta();
        if (!m) [[unlikely]] {
            return seq_paxos_.stop_voting(m.error());
        }
        if (refusal_ && refusal_->n != m->promise) {
            refusal_.reset();
        }
        auto first = std::min(seq_paxos_.get_verified_idx(), m->applied_idx);
        std::uint64_t committed_applied_idx = m->applied_idx;
        if (pool_) {
            committed_applied_idx = read_the_committed_meta().applied_idx;
            first = std::min(first, committed_applied_idx);
        }
        const auto tail = seq_paxos_.read_the_open_log(first, m->log_len);
        if (!tail) [[unlikely]] {
            return seq_paxos_.stop_voting(tail.error());
        }
        const auto at = [&tail, first](const std::uint64_t k) -> const entry& { return tail->entries[k - first - 1]; };
        auto verified = seq_paxos_.get_verified_idx();
        std::map<std::uint64_t, std::optional<refusal_reason>> verdicts;
        if (pool_) {
            const done_log log{committed_applied_idx, tail->entries.subspan(committed_applied_idx - first), tail->owner};
            auto judged = judge_on_the_pool(log, *m, verified);
            if (!judged) [[unlikely]] {
                return seq_paxos_.stop_voting(judged.error());
            }
            verdicts = std::move(*judged);
        }
        std::optional<std::uint64_t> passed;
        std::optional<refusal_reason> reason;
        std::optional<base_write_set> base;
        auto base_below = m->applied_idx + 1;
        for (;;) {
            const auto index = verified + 1;
            if (index > m->log_len || (refusal_ && refusal_->index == index && index > m->applied_idx)) {
                break;
            }
            if (index > m->applied_idx && pool_) {
                if (entry_is_a_request(at(index))) {
                    const auto v = verdicts.find(index);
                    if (v == verdicts.end()) [[unlikely]] {
                        throw std::logic_error("konsens: the check pool has no verdict for an index of the step");
                    }
                    reason = v->second;
                    if (reason) {
                        break;
                    }
                }
            } else if (index > m->applied_idx) {
                const done_log b{m->applied_idx,
                                 tail->entries.subspan(m->applied_idx - first, index - 1 - m->applied_idx), tail->owner};
                if (!base) {
                    base.emplace(begin_an_empty_write_set());
                }
                write_the_done_results(b, base_below, index, *base);
                base_below = index;
                reason = check_the_done_record(b, at(index), *base);
                if (reason) {
                    break;
                }
            }
            passed = index;
            verified = m->log_len;
            for (auto k = index + 1; k <= m->log_len; ++k) {
                if (entry_is_a_request(at(k))) {
                    verified = k - 1;
                    break;
                }
            }
        }
        base.reset();
        if (passed) {
            if (auto r = seq_paxos_.pass_the_checked_done_record(*passed); !r) [[unlikely]] {
                return r;
            }
        }
        if (reason) {
            refusal_ = refused{m->promise, verified + 1, *reason};
            send_the_refusal(m->promise);
        }
        return {};
    }

    std::expected<std::map<std::uint64_t, std::optional<refusal_reason>>, std::error_code>
    judge_on_the_pool(const done_log& log, const meta_record& m, const std::uint64_t verified)
    {
        std::vector<std::uint64_t> indexes;
        for (auto index = verified + 1; index <= m.log_len; ++index) {
            if (refusal_ && refusal_->index == index && index > m.applied_idx) {
                break;
            }
            if (index > m.applied_idx && entry_is_a_request(log.done[index - 1 - log.applied_idx])) {
                indexes.push_back(index);
            }
        }
        std::vector<std::span<const std::byte>> owns;
        owns.reserve(indexes.size());
        const auto own_log = log.done.subspan(m.applied_idx - log.applied_idx);
        for (const auto k : indexes) {
            const done_log b{m.applied_idx, own_log.first(k - 1 - m.applied_idx), log.owner};
            owns.push_back(find_the_own_result_on(b, log.done[k - 1 - log.applied_idx]));
        }
        auto& threads = pool_->threads;
        const auto ranges = std::min(threads.size() + 1, indexes.size());
        std::vector<check_job> jobs;
        jobs.reserve(ranges);
        for (std::size_t r = 0; r < ranges; ++r) {
            const auto from = indexes.size() * r / ranges;
            const auto to = indexes.size() * (r + 1) / ranges;
            jobs.push_back({this, log, m.applied_idx, std::span{indexes}.subspan(from, to - from),
                            std::span<const std::span<const std::byte>>{owns}.subspan(from, to - from)});
        }
        std::size_t sent = 0;
        std::optional<std::error_code> send_failure;
        for (std::size_t r = 1; r < jobs.size(); ++r) {
            threads[r - 1]->job = &jobs[r];
            if (auto s = pool_->answers.msg_ring(threads[r - 1]->jobs, r - 1); !s) [[unlikely]] {
                send_failure = s.error();
                break;
            }
            ++sent;
        }
        check_answer own;
        if (!jobs.empty() && !send_failure) {
            own.reasons.resize(jobs[0].indexes.size());
            try {
                auto base = begin_an_empty_write_set();
                judge_a_range(jobs[0], m.applied_idx, base, own);
            } catch (...) {
                own.fault = std::current_exception();
            }
        }
        for (std::size_t i = 0; i < sent; ++i) {
            if (auto w = pool_->answers.wait_cqe(); !w && !send_failure) [[unlikely]] {
                send_failure = w.error();
            }
        }
        if (send_failure) [[unlikely]] {
            throw ring_error(*send_failure, "konsens: the check pool failed to send a job or to get its answer");
        }
        std::map<std::uint64_t, std::optional<refusal_reason>> verdicts;
        for (std::size_t r = 0; r < jobs.size(); ++r) {
            auto& a = r == 0 ? own : threads[r - 1]->answer;
            for (std::size_t i = 0; i < jobs[r].indexes.size(); ++i) {
                if (a.fault) {
                    std::rethrow_exception(std::exchange(a.fault, nullptr));
                }
                if (a.read_failure) [[unlikely]] {
                    return std::unexpected(*a.read_failure);
                }
                verdicts.emplace(jobs[r].indexes[i], a.reasons[i]);
                if (a.reasons[i]) {
                    return verdicts;
                }
            }
        }
        return verdicts;
    }

    void send_the_refusal(const ballot promise)
    {
        if (!refusal_ || refusal_->n != promise) {
            return;
        }
        if (promise.pid == seq_paxos_.get_pid()) {
            count_a_refusal(promise, promise.pid, refusal_->index);
            return;
        }
        if (promise.pid != 0) {
            execute_verify_outgoing_.emplace_back(paxos_message{seq_paxos_.get_pid(), promise.pid, *refusal_});
        }
    }

    std::span<const std::byte> find_the_own_result_on(const done_log& b, const entry& record) const
    {
        for (auto k = b.applied_idx + 1; k <= b.log_len(); ++k) {
            const auto& e = b.done[k - b.applied_idx - 1];
            if (!entry_is_a_request(e)) {
                continue;
            }
            const auto o = own_.find(k);
            if (o == own_.end() || e.rejected || o->second.bytes != e.result) {
                return {};
            }
        }
        const auto o = own_.find(b.log_len() + 1);
        if (o == own_.end() || o->second.request != request_of(record)) {
            return {};
        }
        return o->second.bytes;
    }

    std::optional<refusal_reason> check_the_done_record(const done_log& b, const entry& e, base_write_set& w)
    {
        if (!entry_is_a_request(e)) {
            return std::nullopt;
        }
        return judge_the_done_record(b, e, find_the_own_result_on(b, e), w);
    }

    template <typename W>
    std::optional<refusal_reason> judge_the_done_record(const done_log& b, const entry& e,
                                                        std::span<const std::byte> own, W& w) const
    {
        const auto q = b.log_len() + 1;
        if (compute_result_crc(q, e.result) != e.result_crc) [[unlikely]] {
            return refusal_reason::crc_mismatch;
        }
        std::vector<std::byte> ran;
        if (own.empty()) {
            ran = run_on_the_base(request_of(e), q, w).bytes;
            own = ran;
        }
        if (e.rejected) {
            return check_the_rejected_record(e, q, own);
        }
        const bool again = !results_agree(own, e.result, float_rule_of(machine_));
        const bool still =
            again && !results_agree(run_on_the_base(request_of(e), q, w).bytes, e.result, float_rule_of(machine_));
        const bool listed = std::ranges::contains(e.out, seq_paxos_.get_pid());
        if (listed ? !still : still) {
            return listed ? refusal_reason::wrong_list : refusal_reason::result_differs;
        }
        if (!decode_result(b.owner, e.result)) [[unlikely]] {
            return refusal_reason::result_differs;
        }
        return std::nullopt;
    }

    std::optional<refusal_reason> check_the_rejected_record(const entry& e, const std::uint64_t q,
                                                            const std::span<const std::byte> own) const
    {
        const auto answers = decode_chosen_results(e.result);
        if (!answers) [[unlikely]] {
            return refusal_reason::rejected_has_a_majority;
        }
        const auto self = seq_paxos_.get_pid();
        std::vector<std::span<const std::byte>> counted{own};
        for (const auto& c : *answers) {
            if (c.node != self && c.chosen.index == q) {
                counted.push_back(c.chosen.result);
            }
        }
        const auto majority = nodes_.size() / 2 + 1;
        for (const auto& c : counted) {
            const auto agreeing = std::ranges::count_if(
                counted, [this, &c](const auto& x) { return results_agree(x, c, float_rule_of(machine_)); });
            if (static_cast<std::size_t>(agreeing) >= majority) {
                return refusal_reason::rejected_has_a_majority;
            }
        }
        return std::nullopt;
    }

    result propose_before_the_step()
    {
        if (auto r = check_the_done_records(); !r) [[unlikely]] {
            return r;
        }
        if (!seq_paxos_.votes()) {
            return {};
        }
        if (seq_paxos_.get_state() != std::pair{role::leader, phase::accept}) {
            for (auto& e : std::exchange(waiting_, {})) {
                if (auto r = seq_paxos_.append(std::move(e)); !r) [[unlikely]] {
                    return r;
                }
            }
            if (seq_paxos_.get_state().first != role::leader) {
                answers_in_.clear();
            }
            if (seq_paxos_.get_state() != std::pair{role::leader, phase::prepare} ||
                !seq_paxos_.get_leader_state().taken) {
                return {};
            }
            if (auto r = select_the_taken_entries(); !r || seq_paxos_.get_state().second != phase::accept) {
                return r;
            }
        }
        if (auto r = seq_paxos_.begin_step(); !r) [[unlikely]] {
            return r;
        }
        const auto m = seq_paxos_.read_meta();
        if (!m) [[unlikely]] {
            return seq_paxos_.stop_voting(m.error());
        }
        const auto n = seq_paxos_.get_leader_state().n_leader;
        selection_.reset();
        assign_the_tasks(n, m->log_len);
        for (const auto& [from, x] : std::exchange(refusals_in_, {})) {
            count_a_refusal(x.n, from, x.index);
        }
        if (const auto refused = find_the_first_entry_that_a_majority_refused(n)) [[unlikely]] {
            if (selected_up_to_ && selected_up_to_->first == n && *refused <= selected_up_to_->second) {
                write_the_proof_and_throw({proof_kind::refused_by_a_majority, *refused, n, 0, 0},
                                          make_error_code(paxos_errc::result_differs),
                                          "konsens: a majority refused an entry that this leader selected");
            }
            ble_.take_over_above(n);
            return seq_paxos_.handle_leader(ble_.get_current_ballot());
        }
        return append_the_own_results(m->applied_idx, m->log_len);
    }

    void count_a_refusal(const ballot n, const node_id from, const std::uint64_t index)
    {
        if (!std::ranges::contains(nodes_, from)) [[unlikely]] {
            return;
        }
        if (refusals_ballot_ != n) {
            refusals_.clear();
            refusals_ballot_ = n;
        }
        refusals_.insert({index, from});
    }

    std::optional<std::uint64_t> find_the_first_entry_that_a_majority_refused(const ballot n) const
    {
        if (refusals_ballot_ != n) {
            return std::nullopt;
        }
        for (auto first = refusals_.begin(); first != refusals_.end();) {
            const auto end = refusals_.lower_bound({first->first + 1, 0});
            if (static_cast<std::size_t>(std::distance(first, end)) >= nodes_.size() / 2 + 1) {
                return first->first;
            }
            first = end;
        }
        return std::nullopt;
    }

    result select_the_taken_entries()
    {
        if (auto r = seq_paxos_.begin_step(); !r) [[unlikely]] {
            return r;
        }
        const auto& leader = seq_paxos_.get_leader_state();
        const auto& t = *leader.taken;
        const auto n = leader.n_leader;
        const auto d = t.decided_idx;
        if (!selection_ || selection_->get_ballot() != n) {
            const auto above = seq_paxos_.read_the_taken_entries(t, d, t.log_len());
            if (!above) [[unlikely]] {
                return seq_paxos_.stop_voting(above.error());
            }
            selection_ = selection::with(n, nodes_, d, float_rule_of(machine_), *above);
            tasks_.clear();
            tasks_ballot_ = n;
            own_.erase(own_.upper_bound(d), own_.end());
            for (std::uint64_t k = 0; k < above->size(); ++k) {
                tasks_.emplace(d + 1 + k, request_of((*above)[k]));
            }
            resend_work_ = true;
        }
        if (resend_work_) {
            if (auto r = send_the_tasks(t, std::nullopt); !r) [[unlikely]] {
                return r;
            }
            resend_work_ = false;
        }
        count_the_answers();
        const auto open = open_tasks_after(d);
        ask_to_run_again(selection_->select_results({d, open}));
        auto done = selection_->find_the_done_records({d, open});
        if (done.size() < open.size() && (done.empty() || !done.back().rejected)) {
            return {};
        }
        const auto selected = d + done.size();
        if (done.size() < open.size()) {
            const auto rest = seq_paxos_.read_the_taken_entries(t, selected - 1, t.log_len());
            if (!rest) [[unlikely]] {
                return seq_paxos_.stop_voting(rest.error());
            }
            if (done.back() == rest->front()) {
                done.insert(done.end(), std::next(rest->begin()), rest->end());
            }
        }
        selected_up_to_ = {n, selected};
        tasks_.clear();
        selection_.reset();
        own_.erase(own_.upper_bound(selected), own_.end());
        return seq_paxos_.accept_the_selected_entries(done);
    }

    void assign_the_tasks(const ballot n, const std::uint64_t log_len)
    {
        if (tasks_ballot_ != n) {
            tasks_.clear();
            tasks_ballot_ = n;
        }
        auto next = log_len + tasks_.size() + 1;
        resend_work_ = false;
        auto proposals = std::exchange(seq_paxos_.buffered_proposals_, {});
        std::ranges::move(std::exchange(waiting_, {}), std::back_inserter(proposals));
        for (auto& e : proposals) {
            if (!refuse_if_reconfiguring() || !refuse_if_the_cluster_shuts_down()) [[unlikely]] {
                break;
            }
            if (entry_is_a_stop_sign(e) && !decode_cluster_config(e.payload)) [[unlikely]] {
                continue;
            }
            tasks_.emplace(next, request_of(std::move(e)));
            next += 1;
        }
    }

    result send_the_tasks(const taken_log& t, const std::optional<node_id> only)
    {
        const auto& leader = seq_paxos_.get_leader_state();
        const auto d = t.decided_idx;
        for (const auto f : leader.get_promised_followers()) {
            if (only && *only != f) {
                continue;
            }
            const auto from = std::min(leader.get_promise_meta(f).decided_idx, d);
            const auto base = seq_paxos_.read_the_taken_entries(t, from, d);
            if (!base) [[unlikely]] {
                return seq_paxos_.stop_voting(base.error());
            }
            for (const auto& [index, e] : tasks_) {
                execute_verify_outgoing_.emplace_back(paxos_message{seq_paxos_.get_pid(), f,
                                                                    work{leader.n_leader,
                                                                         index,
                                                                         e,
                                                                         compute_entry_crc(index, e),
                                                                         d,
                                                                         t.decided_chain_hash,
                                                                         {*base, from}}});
            }
        }
        return {};
    }

    std::vector<std::reference_wrapper<const entry>> open_tasks_after(const std::uint64_t log_len) const
    {
        std::vector<std::reference_wrapper<const entry>> open;
        for (auto it = tasks_.upper_bound(log_len); it != tasks_.end() && it->first == log_len + open.size() + 1;
             ++it) {
            open.push_back(it->second);
        }
        return open;
    }

    result append_the_own_results(const std::uint64_t applied_idx, const std::uint64_t log_len)
    {
        const auto open = open_tasks_after(log_len);
        if (open.empty()) {
            return {};
        }
        const auto log = seq_paxos_.read_the_open_log(applied_idx, log_len);
        if (!log) [[unlikely]] {
            return seq_paxos_.stop_voting(log.error());
        }
        run_the_tasks({log_len - log->entries.size(), log->entries, log->owner});
        std::vector<entry> done;
        for (std::uint64_t k = 0; k < open.size(); ++k) {
            const auto index = log_len + 1 + k;
            auto e = open[k].get();
            if (entry_is_a_request(e)) {
                const auto o = own_.find(index);
                if (o == own_.end()) [[unlikely]] {
                    break;
                }
                e.result = o->second.bytes;
                e.result_crc = o->second.crc;
            }
            done.push_back(std::move(e));
        }
        if (done.empty()) {
            return {};
        }
        if (auto r = seq_paxos_.accept_entries_leader(done); !r) [[unlikely]] {
            return r;
        }
        tasks_.erase(tasks_.begin(), tasks_.upper_bound(log_len + done.size()));
        return check_the_done_records();
    }

    void count_the_answers()
    {
        for (const auto& [from, x] : std::exchange(answers_in_, {})) {
            selection_->count_answer(from, x);
        }
    }

    void ask_to_run_again(const std::span<const try_again_target> targets)
    {
        for (const auto& t : targets) {
            if (t.node != seq_paxos_.get_pid()) {
                execute_verify_outgoing_.emplace_back(
                    paxos_message{seq_paxos_.get_pid(), t.node, try_again{selection_->get_ballot(), t.index}});
            }
        }
    }

    result apply_the_done_records()
    {
        auto& w = *seq_paxos_.txn_;
        const auto m = seq_paxos_.read_meta();
        if (!m) [[unlikely]] {
            return seq_paxos_.stop_voting(m.error());
        }
        if (m->applied_idx >= m->decided_idx) {
            return {};
        }
        const auto log = seq_paxos_.read_the_open_log(m->applied_idx, m->log_len);
        if (!log) [[unlikely]] {
            return seq_paxos_.stop_voting(log.error());
        }
        const auto entries = log->entries.first(m->decided_idx - m->applied_idx);
        for (auto k = m->applied_idx + 1; k <= m->decided_idx; ++k) {
            const auto& e = entries[k - m->applied_idx - 1];
            if (entry_is_a_stop_sign(e) && k > seq_paxos_.get_config_first_idx()) [[unlikely]] {
                next_config_ = read_the_next_configuration(e);
            }
            if (!entry_is_a_request(e)) {
                continue;
            }
            const auto r = e.rejected ? std::nullopt : decode_result(log->owner, e.result);
            if (!r) [[unlikely]] {
                reply_to_the_client(e, k, nullptr);
                continue;
            }
            if (const auto crc = compute_result_crc(k, e.result); crc != e.result_crc) [[unlikely]] {
                write_the_proof_and_throw({proof_kind::result_crc, k, seq_paxos_.mark_.promise, e.result_crc, crc},
                                          make_error_code(paxos_errc::result_differs),
                                          "konsens: a chosen result fails its CRC on this node");
            }
            const bool listed = std::ranges::contains(e.out, seq_paxos_.get_pid());
            if (listed || k > seq_paxos_.get_verified_idx()) {
                const auto own = encode_result(run_request(request_of(e), begin_an_empty_write_set()));
                const fault_proof proof{listed ? proof_kind::listed_result_differs : proof_kind::chosen_result_differs,
                                        k, seq_paxos_.mark_.promise, e.result_crc, compute_result_crc(k, own)};
                if (!results_agree(own, e.result, float_rule_of(machine_))) [[unlikely]] {
                    write_the_proof_and_throw(proof, make_error_code(paxos_errc::result_differs),
                                              "konsens: the result of this node differs from the chosen result");
                }
                if (listed) {
                    log_records_.push_back({proof_kind::wrong_list, proof.index, proof.n, proof.crc, proof.other_crc});
                }
            }
            write_the_result(e, k, *r, w);
            if (built_for_debugging && !written_values_read_back(*r, w)) [[unlikely]] {
                write_the_proof_and_throw({proof_kind::read_back, k, seq_paxos_.mark_.promise, e.result_crc, 0},
                                          make_error_code(paxos_errc::result_differs),
                                          "konsens: a value that the node wrote reads back different");
            }
            reply_to_the_client(e, k, &*r);
        }
        const auto crc = seq_paxos_.read_prefix_chain_hash(m->decided_idx);
        if (!crc) [[unlikely]] {
            return seq_paxos_.stop_voting(crc.error());
        }
        write_or_throw(w.set_applied(m->decided_idx, *crc));
        own_.erase(own_.begin(), own_.upper_bound(m->decided_idx));
        if (m->decided_idx > seq_paxos_.get_verified_idx()) {
            return seq_paxos_.pass_the_checked_done_record(m->decided_idx);
        }
        return {};
    }

    static bool written_values_read_back(const request_result_view& r, const typename S::transaction& w)
    {
        for (auto m = r.mutations.begin(); m != r.mutations.end(); ++m) {
            if (std::any_of(std::next(m), r.mutations.end(),
                            [&m](const mutation_view& later) { return std::ranges::equal(later.key, m->key); })) {
                continue;
            }
            const auto found = read_or_throw(w.find(m->key));
            if (found.has_value() != m->value.has_value() ||
                (found && !std::ranges::equal(*found, *m->value))) [[unlikely]] {
                return false;
            }
        }
        return true;
    }

    static std::error_code error_of(const std::uint64_t error)
    {
        for (const auto known : {client_errc::session_expired, client_errc::stale_request}) {
            if (error == static_cast<std::uint64_t>(std::to_underlying(known))) {
                return make_error_code(known);
            }
        }
        return make_error_code(client_errc::rejected);
    }

    void reply_to_the_client(const entry& e, const std::uint64_t index, const request_result_view* const r)
    {
        const auto response = [r]() -> std::expected<std::vector<std::byte>, std::error_code> {
            if (r == nullptr) [[unlikely]] {
                return std::unexpected(make_error_code(client_errc::rejected));
            }
            if (r->error != 0) [[unlikely]] {
                return std::unexpected(error_of(r->error));
            }
            return std::vector<std::byte>(r->reply.begin(), r->reply.end());
        };
        auto& replies = index <= seq_paxos_.mark_.log_len ? replies_before_the_sync_ : client_replies_;
        switch (e.kind) {
        case entry_kind::register_client:
            if (e.pid == seq_paxos_.get_pid() && registrations_.erase(e.client_id) > 0) {
                replies.push_back({e.client_id, index, response()});
            }
            break;
        case entry_kind::client_request:
            if (const auto it = requests_.find({e.session, e.request_number}); it != requests_.end()) {
                replies.push_back({it->second.client_id, e.session, response(), e.request_number});
                requests_.erase(it);
            }
            break;
        case entry_kind::expire_session:
            if (const auto it = expirations_.find(e.session); it != expirations_.end()) {
                replies.push_back({it->second, e.session, response()});
                expirations_.erase(it);
            }
            break;
        case entry_kind::normal:
        case entry_kind::stop_sign:
        case entry_kind::cluster_shutdown:
            break;
        }
    }

    static cluster_config read_the_next_configuration(const entry& stop_sign)
    {
        auto next = decode_cluster_config(stop_sign.payload);
        if (!next) [[unlikely]] {
            throw std::logic_error("konsens: a decided StopSign carries no cluster_config");
        }
        return std::move(*next);
    }

    static std::optional<float_rule> float_rule_of(const M& m)
    {
        if constexpr (requires { m.float_digits; m.float_denominator; }) {
            return float_rule{m.float_digits, m.float_denominator};
        } else if constexpr (requires { m.float_digits; }) {
            return float_rule{m.float_digits, std::nullopt};
        } else {
            return std::nullopt;
        }
    }

    static std::vector<std::byte> round_the_data_item(std::vector<std::byte> data_item, const float_rule& rule)
    {
        if (!holds_one_data_item(data_item)) [[unlikely]] {
            throw std::logic_error(
                "konsens: a state machine with float_digits gives its reply and each value as one encoded CBOR data item");
        }
        if (!rule.float_denominator) {
            return data_item;
        }
        return round_each_float(data_item, *rule.float_denominator).value();
    }

    template <typename W>
    request_result run_request(const entry& e, const W& t) const
    {
        if (e.kind != entry_kind::client_request) {
            return {0, {}, {}};
        }
        const auto s = read_or_throw(t.find_session(e.session));
        if (!s) [[unlikely]] {
            return {static_cast<std::uint64_t>(std::to_underlying(client_errc::session_expired)), {}, {}};
        }
        if (e.request_number > s->request_number) {
            auto a = machine_.apply(e.payload, transaction_view<W>{t});
            if constexpr (requires { machine_.float_digits; }) {
                a.reply = round_the_data_item(std::move(a.reply), *float_rule_of(machine_));
                for (auto& m : a.mutations) {
                    if (m.value) {
                        m.value = round_the_data_item(std::move(*m.value), *float_rule_of(machine_));
                    }
                }
            }
            return {0, std::move(a.reply), std::move(a.mutations)};
        }
        if (e.request_number == s->request_number && s->request_number != 0) {
            return {0, s->reply, {}};
        }
        return {static_cast<std::uint64_t>(std::to_underlying(client_errc::stale_request)), {}, {}};
    }

    template <typename T>
    static void write_the_result(const entry& e, const std::uint64_t index, const request_result_view& r, T& w)
    {
        switch (e.kind) {
        case entry_kind::register_client:
            write_or_throw(w.insert_or_assign_session(index, {}));
            break;
        case entry_kind::expire_session:
            write_or_throw(w.erase_session(e.session));
            break;
        case entry_kind::client_request:
            if (r.error != 0) {
                break;
            }
            for (const auto& m : r.mutations) {
                if (m.value) {
                    write_or_throw(w.insert_or_assign(m.key, *m.value));
                } else {
                    write_or_throw(w.erase(m.key));
                }
            }
            write_or_throw(w.insert_or_assign_session(e.session, {e.request_number, {r.reply.begin(), r.reply.end()}}));
            break;
        case entry_kind::normal:
        case entry_kind::stop_sign:
        case entry_kind::cluster_shutdown:
            break;
        }
    }

    void forget_the_runs()
    {
        own_.clear();
        tasks_.clear();
        tasks_ballot_.reset();
        works_in_.clear();
        answered_.reset();
        selection_.reset();
        answers_in_.clear();
        try_agains_in_.clear();
        refusals_in_.clear();
        refusal_.reset();
        verify_base_.reset();
        verify_sync_ = {};
        refusals_.clear();
        refusals_ballot_.reset();
    }

    base_write_set begin_the_base(const done_log& b, const std::uint64_t below)
    {
        auto w = begin_an_empty_write_set();
        write_the_done_results(b, b.applied_idx + 1, below, w);
        for (auto it = own_.upper_bound(b.log_len()); it != own_.end() && it->first < below; ++it) {
            write_the_result(it->second.request, it->first, static_cast<request_result_view>(it->second.result), w);
        }
        return w;
    }

    template <typename W>
    static void write_the_done_results(const done_log& b, const std::uint64_t from, const std::uint64_t below, W& w)
    {
        for (auto k = from; k <= b.log_len() && k < below; ++k) {
            const auto& e = b.done[k - b.applied_idx - 1];
            if (!entry_is_a_request(e) || e.rejected) {
                continue;
            }
            if (const auto r = decode_result(b.owner, e.result)) {
                write_the_result(e, k, *r, w);
            }
        }
    }

    template <typename W>
    own_result run_on_the_base(const entry& e, const std::uint64_t index, W& w) const
    {
        auto r = run_request(e, w);
        auto bytes = encode_result(r);
        const auto crc = compute_result_crc(index, bytes);
        return {e, std::move(r), std::move(bytes), crc};
    }

    std::expected<std::optional<std::uint64_t>, std::error_code>
    keep_the_tasks(const ballot promise, const std::uint64_t applied_idx, const std::uint64_t log_len)
    {
        if (tasks_ballot_ != promise) {
            tasks_.clear();
            verify_base_.reset();
            verify_sync_ = {};
            tasks_ballot_ = promise;
        }
        for (const auto& [from, w] : std::exchange(works_in_, {})) {
            if (w.n != promise || from != promise.pid || w.index <= w.decided_idx ||
                compute_entry_crc(w.index, w.request) != w.entry_crc) [[unlikely]] {
                continue;
            }
            const auto base = std::pair{w.decided_idx, w.decided_chain_hash};
            if (verify_base_ != base) {
                const auto own = w.base.sync_idx;
                if (own > log_len || own < applied_idx || own + w.base.suffix.size() != w.decided_idx) {
                    continue;
                }
                const auto chain = seq_paxos_.read_prefix_chain_hash(own);
                if (!chain) [[unlikely]] {
                    return seq_paxos_.stop_voting(chain.error());
                }
                if (compute_chain_hash(seq_paxos_.sha256_, *chain, own, w.base.suffix) != w.decided_chain_hash) {
                    continue;
                }
                verify_base_ = base;
                verify_sync_ = w.base;
                tasks_.clear();
                own_.erase(own_.upper_bound(w.decided_idx), own_.end());
            }
            if (const auto it = tasks_.find(w.index); it != tasks_.end() && it->second != w.request) {
                own_.erase(own_.lower_bound(w.index), own_.end());
            }
            tasks_.insert_or_assign(w.index, w.request);
        }
        if (!verify_base_) {
            return std::nullopt;
        }
        const auto d = verify_base_->first;
        for (auto it = own_.upper_bound(d); it != own_.end(); ++it) {
            if (const auto t = tasks_.find(it->first); t == tasks_.end() || t->second != it->second.request) {
                own_.erase(it, own_.end());
                break;
            }
        }
        return d;
    }

    void check_the_own_results(const done_log& b)
    {
        for (auto k = b.applied_idx + 1; k <= b.log_len(); ++k) {
            const auto& e = b.done[k - b.applied_idx - 1];
            const auto o = own_.find(k);
            if (!entry_is_a_request(e) || o == own_.end()) {
                continue;
            }
            if (e.rejected || o->second.bytes != e.result || o->second.request != request_of(e)) {
                own_.erase(o, own_.end());
                return;
            }
        }
    }

    std::optional<std::uint64_t> run_the_tasks(const done_log& b)
    {
        std::optional<std::uint64_t> first;
        std::optional<base_write_set> base;
        for (auto q = b.log_len() + 1;; ++q) {
            const auto t = tasks_.find(q);
            if (t == tasks_.end()) {
                break;
            }
            if (!entry_is_a_request(t->second) || own_.contains(q)) {
                continue;
            }
            if (!base) {
                base.emplace(begin_the_base(b, q));
            }
            auto o = run_on_the_base(t->second, q, *base);
            write_the_result(o.request, q, static_cast<request_result_view>(o.result), *base);
            own_.emplace(q, std::move(o));
            if (!first) {
                first = q;
            }
        }
        return first;
    }

    void run_again(const done_log& b, const std::uint64_t index)
    {
        auto w = begin_the_base(b, index);
        auto& held = own_.at(index);
        auto o = run_on_the_base(held.request, index, w);
        if (o.bytes != held.bytes) {
            held = std::move(o);
            own_.erase(own_.upper_bound(index), own_.end());
        }
    }

    answer answer_from(const ballot n, const std::uint64_t pointer, const std::uint64_t from,
                       const std::uint64_t second_run) const
    {
        answer a{n, pointer, from, 0, {}, second_run};
        for (auto it = own_.upper_bound(pointer); it != own_.end(); ++it) {
            if (it->first < from) {
                a.base_crc = extend_base_crc(a.base_crc, it->first, it->second.crc);
            } else {
                a.results.push_back({it->first, it->second.bytes, it->second.crc});
            }
        }
        return a;
    }

    void send_answer(const node_id to, answer a)
    {
        if (to == 0) {
            return;
        }
        if (to == seq_paxos_.get_pid()) {
            if (selection_ && selection_->get_ballot() == a.n) {
                selection_->count_answer(to, a);
            }
            return;
        }
        execute_verify_outgoing_.emplace_back(paxos_message{seq_paxos_.get_pid(), to, std::move(a)});
    }

    void run_again_for_the_leader(const done_log& b, const ballot n)
    {
        const auto self = seq_paxos_.get_pid();
        for (const auto index : get_own_result_indexes()) {
            if (index <= b.log_len() || !own_.contains(index) || !selection_->asked_to_run_again(self, index) ||
                selection_->ran_again(self, index)) {
                continue;
            }
            run_again(b, index);
            selection_->count_answer(self, answer_from(n, b.log_len(), index, index));
        }
    }

    result execute_verify()
    {
        if (!seq_paxos_.votes()) {
            forget_the_runs();
            return {};
        }
        const auto m = seq_paxos_.read_meta();
        if (!m) [[unlikely]] {
            return seq_paxos_.stop_voting(m.error());
        }
        const auto promise = m->promise;
        if (resend_answer_) {
            send_the_refusal(promise);
        }
        const auto state = seq_paxos_.get_state();
        const auto& taken = seq_paxos_.get_leader_state().taken;
        auto held = std::make_shared<std::vector<entry>>();
        std::uint64_t pointer = 0;
        if (state == std::pair{role::leader, phase::prepare} && taken) {
            pointer = taken->decided_idx;
            auto base = seq_paxos_.read_the_taken_entries(*taken, m->applied_idx, pointer);
            if (!base) [[unlikely]] {
                return seq_paxos_.stop_voting(base.error());
            }
            *held = std::move(*base);
        } else if (state == std::pair{role::follower, phase::prepare}) {
            const auto d = keep_the_tasks(promise, m->applied_idx, m->log_len);
            if (!d) [[unlikely]] {
                return std::unexpected(d.error());
            }
            if (!*d) {
                resend_answer_ = false;
                return {};
            }
            pointer = **d;
            const auto log = seq_paxos_.read_the_open_log(m->applied_idx, m->log_len);
            if (!log) [[unlikely]] {
                return seq_paxos_.stop_voting(log.error());
            }
            const auto own = log->entries.first(verify_sync_.sync_idx - m->applied_idx);
            held->assign(own.begin(), own.end());
            held->insert(held->end(), verify_sync_.suffix.begin(), verify_sync_.suffix.end());
        } else {
            if (state.first != role::leader) {
                tasks_.clear();
                tasks_ballot_.reset();
                verify_base_.reset();
                verify_sync_ = {};
            }
            works_in_.clear();
            try_agains_in_.clear();
            answers_in_.clear();
            resend_answer_ = false;
            return {};
        }
        const done_log b{m->applied_idx, *held, held};
        check_the_own_results(b);
        const auto first = run_the_tasks(b);
        const auto answered = std::pair{promise, pointer};
        if (own_.upper_bound(pointer) != own_.end() && (resend_answer_ || answered_ != answered)) {
            send_answer(promise.pid, answer_from(promise, pointer, pointer + 1, 0));
            answered_ = answered;
        } else if (first) {
            send_answer(promise.pid, answer_from(promise, pointer, *first, 0));
            answered_ = answered;
        }
        resend_answer_ = false;
        for (const auto& [from, t] : std::exchange(try_agains_in_, {})) {
            if (t.n != promise || t.index <= pointer || !own_.contains(t.index)) {
                continue;
            }
            run_again(b, t.index);
            send_answer(from, answer_from(promise, pointer, t.index, t.index));
        }
        if (!selection_) {
            answers_in_.clear();
            return {};
        }
        count_the_answers();
        const auto n = selection_->get_ballot();
        run_again_for_the_leader(b, n);
        const auto open = open_tasks_after(pointer);
        ask_to_run_again(selection_->select_results({pointer, open}));
        run_again_for_the_leader(b, n);
        return {};
    }

    void index_reads()
    {
        for (const auto& x : seq_paxos_.take_indexed_reads()) {
            const auto it = reads_.find(x.read);
            if (it == reads_.end() || it->second.read_index) {
                continue;
            }
            it->second.read_index = x.read_index;
            it->second.ballot = x.ballot;
        }
    }

    void drop_reads_of_an_old_promise(const ballot promise)
    {
        std::erase_if(reads_, [this, promise](const auto& r) {
            if (r.second.ballot == promise) {
                return false;
            }
            client_replies_.push_back({r.second.client_id, 0, std::unexpected(make_error_code(client_errc::retry))});
            return true;
        });
    }

    void drop_writes_of_an_old_promise(const ballot promise)
    {
        std::erase_if(requests_, [this, promise](const auto& r) {
            if (r.second.ballot == promise) {
                return false;
            }
            client_replies_.push_back({r.second.client_id, r.first.first,
                                       std::unexpected(make_error_code(client_errc::retry)), r.first.second});
            return true;
        });
    }

    void answer_indexed_reads()
    {
        if (reads_.empty()) {
            return;
        }
        const auto t = read_or_throw(seq_paxos_.internal_storage_.begin_read_only());
        const auto applied_idx = read_or_throw(seq_paxos_.read_checked_meta(t)).applied_idx;
        const read_view view{t};
        std::erase_if(reads_, [this, applied_idx, &view](const auto& r) {
            if (!r.second.read_index || *r.second.read_index > applied_idx) {
                return false;
            }
            client_replies_.push_back({r.second.client_id, 0, machine_.query(r.second.payload, view)});
            return true;
        });
    }

    void resend_read_index_requests()
    {
        if (seq_paxos_.get_state().first == role::leader) {
            return;
        }
        std::erase_if(reads_, [this](const auto& r) {
            if (r.second.read_index) {
                return false;
            }
            if (seq_paxos_.start_read(r.first)) {
                return false;
            }
            client_replies_.push_back({r.second.client_id, 0, std::unexpected(make_error_code(client_errc::retry))});
            return true;
        });
    }

    sequence_paxos<S> seq_paxos_;
    konsens::node_storage own_storage_;
    ballot_leader_election ble_;
    ble_config ble_config_;
    logical_clock election_clock_;
    logical_clock resend_message_clock_;
    M machine_;
    std::vector<client_reply> client_replies_;
    std::vector<client_reply> replies_before_the_sync_;
    std::vector<client_reply> released_replies_;
    std::vector<fault_proof> log_records_;
    std::vector<fault_proof> released_log_records_;
    std::vector<message> released_messages_;
    std::vector<received> received_batch_;
    std::vector<message> message_batch_;
    std::set<std::uint64_t> registrations_;
    std::map<std::pair<std::uint64_t, std::uint64_t>, client_write> requests_;
    std::map<std::uint64_t, std::uint64_t> expirations_;
    std::map<std::uint64_t, client_read> reads_;
    std::uint64_t last_read_{};
    std::unique_ptr<std::uint64_t> commit_count_ = std::make_unique<std::uint64_t>();
    std::uint64_t nonce_;
    bool sync_by_the_caller_;
    std::vector<held_step> held_steps_;
    std::optional<std::uint64_t> requested_sync_;
    bool build_started_{};
    bool waits_for_the_operator_{};
    bool faulted_{};
    bool stopped_{};
    bool phase_two_open_{};
    std::vector<node_id> nodes_;
    std::map<std::uint64_t, own_result> own_;
    std::optional<std::pair<ballot, std::uint64_t>> answered_;
    std::optional<konsens::selection> selection_;
    std::vector<std::pair<node_id, answer>> answers_in_;
    std::vector<std::pair<node_id, try_again>> try_agains_in_;
    std::vector<std::pair<node_id, refused>> refusals_in_;
    std::vector<std::pair<node_id, work>> works_in_;
    std::map<std::uint64_t, entry> tasks_;
    std::optional<ballot> tasks_ballot_;
    std::optional<std::pair<std::uint64_t, chain_hash>> verify_base_;
    log_sync verify_sync_;
    std::optional<ballot> refusals_ballot_;
    std::set<std::pair<std::uint64_t, node_id>> refusals_;
    std::optional<std::pair<ballot, std::uint64_t>> selected_up_to_;
    bool resend_work_{};
    std::optional<refused> refusal_;
    std::unique_ptr<check_pool> pool_;
    std::vector<message> execute_verify_outgoing_;
    std::vector<entry> waiting_;
    bool resend_answer_{};
    std::optional<cluster_config> next_config_;
    std::uint32_t cluster_shutdown_resends_;
    std::uint64_t automatic_repairs_;
    std::optional<std::pair<node_id, ballot>> taken_cluster_shutdown_;
    std::optional<sent_cluster_shutdown> sent_cluster_shutdown_;
    std::vector<message> cluster_shutdown_outgoing_;
    bool shutting_down_{};
};

}
