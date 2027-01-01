/**
 * @file host.cpp
 * @brief @ref vivarium::Host 、@ref vivarium::Contract 、@ref vivarium::UiTaskQueue
 * の統合実装です。
 */
#include "vivarium/host.hpp"

#include "embedded_python_runtime.hpp"
#include "internal/execution_gate.hpp"
#include "internal/python_sdk_emitter.hpp"
#include "internal/script_supervisor.hpp"
#include "internal/session_discovery.hpp"
#include "internal/sha256.hpp"
#include "internal/transaction_coordinator.hpp"
#include "internal/transport.hpp"
#include "internal/wire_codec.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace vivarium {

// --- UiTaskQueue ---

void UiTaskQueue::invoke_sync(std::function<void()> fn) {
    auto promise = std::make_shared<std::promise<void>>();
    auto settled = std::make_shared<std::atomic<bool>>(false);
    std::future<void> fut = promise->get_future();
    auto run = [fn = std::move(fn), promise, settled]() {
        if (settled->exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        try {
            fn();
            promise->set_value();
        } catch (...) {
            promise->set_exception(std::current_exception());
        }
    };
    auto cancel = [promise, settled]() {
        if (settled->exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        promise->set_exception(std::make_exception_ptr(
            RpcException(ErrorCode::OperationCancelled, "UiTaskQueue が閉鎖されました。")));
    };
    if (!post_cancellable(std::move(run), std::move(cancel))) {
        throw RpcException(ErrorCode::OperationCancelled, "UiTaskQueue は既に閉鎖されています。");
    }
    fut.get();
}

void UiTaskQueue::post(std::function<void()> fn) {
    (void)post_cancellable(std::move(fn), {});
}

bool UiTaskQueue::post_cancellable(std::function<void()> fn, std::function<void()> on_cancel) {
    std::lock_guard lock(mutex_);
    if (closed_) {
        return false;
    }
    queue_.push(QueueItem{std::move(fn), std::move(on_cancel)});
    return true;
}

std::size_t UiTaskQueue::drain(std::size_t max_tasks) {
    std::size_t executed = 0;
    while (max_tasks == 0 || executed < max_tasks) {
        QueueItem item;
        {
            std::lock_guard lock(mutex_);
            if (queue_.empty()) {
                break;
            }
            item = std::move(queue_.front());
            queue_.pop();
        }
        if (item.run) {
            item.run();
        }
        ++executed;
    }
    return executed;
}

void UiTaskQueue::close() noexcept {
    std::queue<QueueItem> pending;
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return;
        }
        closed_ = true;
        pending.swap(queue_);
    }
    while (!pending.empty()) {
        auto item = std::move(pending.front());
        pending.pop();
        if (item.cancel) {
            try {
                item.cancel();
            } catch (...) {
            }
        }
    }
}

bool UiTaskQueue::is_closed() const noexcept {
    std::lock_guard lock(mutex_);
    return closed_;
}

std::size_t UiTaskQueue::pending_count() const {
    std::lock_guard lock(mutex_);
    return queue_.size();
}

// --- Contract ---

Contract::Contract(std::string package_name, ContractOptions options) {
    if (package_name.empty()) {
        throw VivariumException("パッケージ名は空にできません。");
    }
    for (unsigned char c : package_name) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
            throw VivariumException("パッケージ名は小文字 snake_case である必要があります: " +
                                    package_name);
        }
    }
    schema_.package_name = std::move(package_name);
    if (options.env_prefix.empty()) {
        schema_.env_prefix = schema_.package_name;
        for (char& ch : schema_.env_prefix) {
            if (ch >= 'a' && ch <= 'z')
                ch = static_cast<char>(ch - 'a' + 'A');
        }
    } else {
        schema_.env_prefix = std::move(options.env_prefix);
    }
    schema_.app_folder = options.app_folder.empty() ? to_pascal_case(schema_.package_name)
                                                    : std::move(options.app_folder);
}

void Contract::register_method_schema(MethodSchema ms, MethodDescriptor md) {
    const std::size_t dot = ms.wire_name.find('.');
    if (dot != std::string::npos) {
        ms.ns = ms.wire_name.substr(0, dot);
        ms.name = ms.wire_name.substr(dot + 1);
    } else {
        ms.name = ms.wire_name;
    }
    schema_.methods.push_back(std::move(ms));
    methods_.push_back(std::move(md));
}

void Contract::register_event_schema(EventSchema ev) {
    schema_.events.push_back(std::move(ev));
}

std::string Contract::emit_python_sdk_init() const {
    schema_.validate_all();
    return internal::emit_python_init_py(schema_);
}

void Contract::export_python_sdk(const std::string& output_directory) const {
    if (output_directory.empty()) {
        throw VivariumException("output_directory を指定してください。");
    }
    const std::string init_py = emit_python_sdk_init();
    const std::filesystem::path out_path(std::u8string_view(
        reinterpret_cast<const char8_t*>(output_directory.data()), output_directory.size()));
    const std::filesystem::path pkg_dir =
        std::filesystem::absolute(out_path) / schema_.package_name;
    std::filesystem::create_directories(pkg_dir);

    auto write_lf = [](const std::filesystem::path& path, std::string_view text) {
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
    };
    write_lf(pkg_dir / "_errors.py", internal::runtime_templates::kErrorsPy);
    write_lf(pkg_dir / "_shm.py", internal::runtime_templates::kShmPy);
    write_lf(pkg_dir / "_runtime.py", internal::runtime_templates::kRuntimePy);
    write_lf(pkg_dir / "__init__.py", init_py);
    write_lf(pkg_dir / "py.typed", "");
}

// --- Host::Impl ---

struct Host::Impl {
    struct OutboundItem {
        std::string frame;
        bool is_notification = false;
    };

    struct ClientSession {
        std::uint64_t session_id = 0;
        std::unique_ptr<internal::IpcConnection> conn;
        std::atomic<bool> authenticated{false};
        std::atomic<bool> closed{false};
        internal::SessionTxState tx_state;

        std::mutex out_mutex;
        std::condition_variable out_cv;
        std::condition_variable drain_cv;
        std::deque<OutboundItem> outbound;
        std::size_t buffered_notifications = 0;
        std::size_t pending_responses = 0;
        bool writer_busy = false;
        bool out_done = false;
        std::thread writer_thread;

        std::mutex inflight_mutex;
        std::unordered_map<std::string, std::shared_ptr<std::stop_source>> inflight_cancels;

        void enqueue_response(std::string frame, std::size_t max_pending) {
            bool overflow = false;
            {
                std::lock_guard lock(out_mutex);
                if (closed.load() || out_done)
                    return;
                if (max_pending > 0 && pending_responses >= max_pending) {
                    overflow = true;
                } else {
                    ++pending_responses;
                    outbound.push_back({std::move(frame), false});
                }
            }
            if (overflow) {
                close();
                return;
            }
            out_cv.notify_one();
        }

        void enqueue_notification(std::string frame, std::size_t max_notifications) {
            {
                std::lock_guard lock(out_mutex);
                if (closed.load() || out_done)
                    return;
                if (max_notifications > 0 && buffered_notifications >= max_notifications) {
                    return;
                }
                ++buffered_notifications;
                outbound.push_back({std::move(frame), true});
            }
            out_cv.notify_one();
        }

        void wait_outbound_drained(std::chrono::milliseconds timeout) noexcept {
            std::unique_lock lock(out_mutex);
            drain_cv.wait_for(lock, timeout, [&]() {
                return closed.load() || out_done || (outbound.empty() && !writer_busy);
            });
        }

        void drain_and_close(std::chrono::milliseconds timeout) noexcept {
            wait_outbound_drained(timeout);
            close();
        }

        void close() noexcept {
            if (closed.exchange(true))
                return;
            if (conn)
                conn->close();
            {
                std::lock_guard lock(out_mutex);
                out_done = true;
            }
            out_cv.notify_all();
            drain_cv.notify_all();
            std::vector<std::shared_ptr<std::stop_source>> cancels;
            {
                std::lock_guard lock(inflight_mutex);
                for (auto& [_, src] : inflight_cancels)
                    cancels.push_back(src);
                inflight_cancels.clear();
            }
            for (const auto& src : cancels) {
                src->request_stop();
            }
        }
    };

    SchemaIr schema;
    std::unordered_map<std::string, MethodDescriptor> methods;
    HostOptions options;
    std::string auth_token;
    std::string instance_id;
    std::string endpoint;
    std::string session_file_path;

    SharedMemoryManager shm;
    internal::ExecutionGate gate;
    internal::TransactionCoordinator tx;

    std::unique_ptr<internal::IpcListener> listener;
    std::atomic<bool> started{false};
    std::atomic<bool> stopping{false};
    std::atomic<std::uint64_t> next_session_id{1};
    std::atomic<std::uint64_t> next_req_id{1};
    std::atomic<std::uint64_t> next_script_id{1};
    std::atomic<std::size_t> auth_session_count{0};

    struct WorkerSlot {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };

    struct DeadlineScheduler {
        using Clock = std::chrono::steady_clock;

        struct Entry {
            std::uint64_t id = 0;
            std::function<void()> cb;
        };

        std::mutex mu;
        std::condition_variable cv;
        std::multimap<Clock::time_point, Entry> timers;
        std::unordered_map<std::uint64_t, std::multimap<Clock::time_point, Entry>::iterator> index;
        std::uint64_t next_id = 1;
        bool stopping = false;
        std::thread thread;

        DeadlineScheduler() {
            thread = std::thread([this]() { loop(); });
        }

        ~DeadlineScheduler() { shutdown(); }

        std::uint64_t schedule(std::chrono::milliseconds delay, std::function<void()> cb) {
            if (delay.count() <= 0) {
                return 0;
            }
            const auto when = Clock::now() + delay;
            std::uint64_t id = 0;
            {
                std::lock_guard lock(mu);
                if (stopping) {
                    return 0;
                }
                id = next_id++;
                auto it = timers.emplace(when, Entry{id, std::move(cb)});
                index.emplace(id, it);
            }
            cv.notify_all();
            return id;
        }

        void cancel(std::uint64_t id) noexcept {
            if (id == 0) {
                return;
            }
            std::lock_guard lock(mu);
            if (auto it = index.find(id); it != index.end()) {
                timers.erase(it->second);
                index.erase(it);
            }
        }

        void shutdown() noexcept {
            std::thread to_join;
            {
                std::lock_guard lock(mu);
                stopping = true;
                timers.clear();
                index.clear();
                if (thread.joinable()) {
                    to_join = std::move(thread);
                }
            }
            cv.notify_all();
            if (to_join.joinable()) {
                to_join.join();
            }
        }

        void loop() {
            while (true) {
                std::function<void()> fire;
                {
                    std::unique_lock lock(mu);
                    if (stopping) {
                        return;
                    }
                    if (timers.empty()) {
                        cv.wait(lock, [this]() { return stopping || !timers.empty(); });
                        continue;
                    }
                    const auto next_it = timers.begin();
                    // ロック解放中に cancel()
                    // でノードが削除されるため、時刻を値コピーしてから待機する。
                    const Clock::time_point next_when = next_it->first;
                    if (Clock::now() < next_when) {
                        cv.wait_until(lock, next_when);
                        continue;
                    }
                    fire = std::move(next_it->second.cb);
                    index.erase(next_it->second.id);
                    timers.erase(next_it);
                }
                if (fire) {
                    try {
                        fire();
                    } catch (...) {
                    }
                }
            }
        }
    };

    struct WorkerPool {
        static constexpr std::size_t kCoreWarmThreads = 16;
        static constexpr std::size_t kMaxElasticThreads = 256;

        std::mutex mu;
        std::condition_variable cv;
        std::deque<std::function<void()>> queue;
        std::vector<std::thread> threads;
        std::size_t idle_threads = 0;
        bool stopping = false;

        ~WorkerPool() { shutdown(); }

        void submit(std::function<void()> fn) {
            {
                std::lock_guard lock(mu);
                if (stopping) {
                    return;
                }
                queue.push_back(std::move(fn));
                if (idle_threads == 0 && threads.size() < kMaxElasticThreads) {
                    threads.emplace_back([this]() { worker_loop(); });
                }
            }
            cv.notify_one();
        }

        void shutdown() noexcept {
            std::vector<std::thread> to_join;
            {
                std::lock_guard lock(mu);
                stopping = true;
                to_join.swap(threads);
            }
            cv.notify_all();
            for (auto& t : to_join) {
                if (t.joinable()) {
                    t.join();
                }
            }
        }

        void worker_loop() {
            while (true) {
                std::function<void()> task;
                {
                    std::unique_lock lock(mu);
                    ++idle_threads;
                    cv.wait(lock, [this]() { return stopping || !queue.empty(); });
                    --idle_threads;
                    if (stopping && queue.empty()) {
                        return;
                    }
                    task = std::move(queue.front());
                    queue.pop_front();
                }
                try {
                    task();
                } catch (...) {
                }
            }
        }
    };

    std::thread accept_thread;
    std::mutex sessions_mutex;
    std::unordered_map<std::uint64_t, std::shared_ptr<ClientSession>> sessions;
    std::vector<WorkerSlot> session_threads;
    DeadlineScheduler deadline_scheduler;
    WorkerPool worker_pool;
    std::mutex scripts_mutex;
    std::unordered_map<std::uint64_t, std::shared_ptr<internal::ActiveScript>> active_scripts;
    std::mutex pending_ui_mutex;
    std::uint64_t next_ui_wait_id = 1;
    std::unordered_map<std::uint64_t, std::function<void()>> pending_ui_aborts;

    Impl(const Contract& contract, HostOptions opts, TransactionHandler* tx_handler)
        : schema(contract.schema()), options(std::move(opts)),
          auth_token(options.custom_auth_token.empty() ? internal::random_hex(32)
                                                       : options.custom_auth_token),
          instance_id(schema.package_name + "-" +
                      std::to_string(
#ifdef _WIN32
                          static_cast<unsigned long>(GetCurrentProcessId())
#else
                          static_cast<unsigned long>(::getpid())
#endif
                              ) +
                      "-" + internal::random_hex(4)),
          shm(options.max_leases_per_session, options.max_shm_bytes_per_session,
              options.max_total_shm_bytes, options.shared_memory_dir, instance_id),
          tx(
              gate, tx_handler, options.interactive_transaction_timeout, options.max_batch_commands,
              options.allow_interactive_transactions, options.include_exception_details,
              [this](const std::string& name) -> const MethodDescriptor* {
                  auto it = methods.find(name);
                  return it == methods.end() ? nullptr : &it->second;
              },
              [this](const MethodDescriptor& desc, std::uint64_t sid, std::uint64_t req_id,
                     std::uint64_t tx_id, const nlohmann::json& params, std::stop_token st,
                     TransactionLeaseTracker* tracker) {
                  return invoke_method(desc, sid, req_id, nlohmann::json(nullptr), tx_id, params,
                                       std::move(st), tracker);
              },
              [this](const std::string& lid, std::uint64_t sid) {
                  shm.release_lease(lid, sid, /*enforce_owner=*/false);
              },
              options.command_ui_queue != nullptr
                  ? internal::TransactionCoordinator::TxScheduler(
                        [this, q = options.command_ui_queue](std::function<void()> fn) {
                            invoke_on_ui(q, std::move(fn));
                        })
                  : internal::TransactionCoordinator::TxScheduler{}) {
        for (const auto& m : contract.methods()) {
            methods.emplace(m.wire_name, m);
        }
        tx.set_on_timeout_callback([this](std::uint64_t sid) {
            std::lock_guard lock(sessions_mutex);
            if (auto it = sessions.find(sid); it != sessions.end()) {
                it->second->tx_state.timed_out.store(true);
            }
        });
    }

    ~Impl() { stop(); }

    nlohmann::json build_handshake_result() const {
        return {
            {"protocolVersion", Host::kProtocolVersion},
            {"packageName", schema.package_name},
            {"instanceId", instance_id},
            {"windowTitle", options.window_title},
        };
    }

    void invoke_on_ui(UiTaskQueue* ui, std::function<void()> fn) {
        if (stopping.load(std::memory_order_acquire)) {
            throw RpcException(ErrorCode::OperationCancelled, "ホストは停止中です。");
        }
        auto promise = std::make_shared<std::promise<void>>();
        auto settled = std::make_shared<std::atomic<bool>>(false);
        std::future<void> fut = promise->get_future();
        auto abort = [promise, settled]() {
            if (settled->exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            promise->set_exception(std::make_exception_ptr(RpcException(
                ErrorCode::OperationCancelled, "ホスト停止により UI 待機を中断しました。")));
        };
        auto run = [fn = std::move(fn), promise, settled]() {
            if (settled->exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            try {
                fn();
                promise->set_value();
            } catch (...) {
                promise->set_exception(std::current_exception());
            }
        };
        std::uint64_t wait_id = 0;
        {
            std::lock_guard lock(pending_ui_mutex);
            if (stopping.load(std::memory_order_acquire)) {
                throw RpcException(ErrorCode::OperationCancelled, "ホストは停止中です。");
            }
            wait_id = next_ui_wait_id++;
            pending_ui_aborts.emplace(wait_id, abort);
        }
        if (!ui->post_cancellable(std::move(run), abort)) {
            std::lock_guard lock(pending_ui_mutex);
            pending_ui_aborts.erase(wait_id);
            throw RpcException(ErrorCode::OperationCancelled,
                               "UiTaskQueue は既に閉鎖されています。");
        }
        struct WaitGuard {
            Host::Impl* self;
            std::uint64_t id;
            ~WaitGuard() {
                std::lock_guard lock(self->pending_ui_mutex);
                self->pending_ui_aborts.erase(id);
            }
        } guard{this, wait_id};
        fut.get();
    }

    void abort_pending_ui_waits() noexcept {
        std::vector<std::function<void()>> aborts;
        {
            std::lock_guard lock(pending_ui_mutex);
            aborts.reserve(pending_ui_aborts.size());
            for (auto& [_, fn] : pending_ui_aborts) {
                aborts.push_back(std::move(fn));
            }
            pending_ui_aborts.clear();
        }
        for (const auto& fn : aborts) {
            try {
                fn();
            } catch (...) {
            }
        }
    }

    void reap_finished_scripts_locked() {
        for (auto it = active_scripts.begin(); it != active_scripts.end();) {
            if (it->second->is_done()) {
                it = active_scripts.erase(it);
            } else {
                ++it;
            }
        }
    }

    nlohmann::json invoke_method(const MethodDescriptor& desc, std::uint64_t session_id,
                                 std::uint64_t req_id, const nlohmann::json& wire_id,
                                 std::uint64_t tx_id, const nlohmann::json& params,
                                 std::stop_token st, TransactionLeaseTracker* tx_tracker) {
        auto session = find_session(session_id);
        ProgressReporter reporter([this, session, wire_id](const Progress& p) {
            if (!wire_id.is_null() && session && !session->closed.load()) {
                session->enqueue_notification(
                    internal::build_progress_notification(wire_id, p.value, p.message),
                    options.max_buffered_notifications_per_session);
            }
        });
        RequestContext ctx(shm, req_id, tx_id, session_id, std::move(st), std::move(reporter),
                           tx_tracker);
        UiTaskQueue* ui = desc.is_query ? options.query_ui_queue : options.command_ui_queue;
        try {
            if (ui == nullptr) {
                return desc.invoke(ctx, params);
            }
            nlohmann::json result;
            invoke_on_ui(ui, [&]() { result = desc.invoke(ctx, params); });
            return result;
        } catch (...) {
            ctx.rollback_allocated_leases();
            throw;
        }
    }

    std::shared_ptr<ClientSession> find_session(std::uint64_t sid) {
        std::lock_guard lock(sessions_mutex);
        auto it = sessions.find(sid);
        return it == sessions.end() ? nullptr : it->second;
    }

    void spawn_worker(std::function<void()> fn) { worker_pool.submit(std::move(fn)); }

    nlohmann::json handle_shm_alloc(std::uint64_t sid, const nlohmann::json& params) {
        if (!params.is_object()) {
            throw RpcException(ErrorCode::InvalidParams, "rpc.shm.alloc params must be object.");
        }
        const std::string kind = params.value("kind", "blob");
        const bool read_only = params.value("readOnly", false);
        if (kind == "blob") {
            if (!params.contains("byteLength") || !params["byteLength"].is_number_integer()) {
                throw RpcException(ErrorCode::InvalidParams, "byteLength 整数が必要です。");
            }
            return SchemaTraits<BlobRef>::to_json(
                shm.alloc_guest_blob(params["byteLength"].get<std::int64_t>(), read_only, sid));
        }
        if (kind == "tensor") {
            if (!params.contains("dtype") || !params["dtype"].is_string() ||
                !params.contains("shape") || !params["shape"].is_array()) {
                throw RpcException(ErrorCode::InvalidParams, "dtype/shape が必要です。");
            }
            std::vector<std::int64_t> shape;
            for (const auto& d : params["shape"]) {
                shape.push_back(d.get<std::int64_t>());
            }
            return SchemaTraits<TensorRef>::to_json(
                shm.alloc_guest_tensor(params["dtype"].get<std::string>(), shape, read_only, sid));
        }
        throw RpcException(ErrorCode::InvalidParams, "未知の shm kind です: " + kind);
    }

    nlohmann::json handle_shm_release(std::uint64_t sid, const nlohmann::json& params) {
        if (!params.is_object() || !params.contains("leaseId") || !params["leaseId"].is_string()) {
            throw RpcException(ErrorCode::InvalidParams, "leaseId 文字列が必要です。");
        }
        const bool released =
            shm.release_lease(params["leaseId"].get<std::string>(), sid, /*enforce_owner=*/true);
        return {{"released", released}};
    }

    void process_frame(const std::shared_ptr<ClientSession>& session,
                       const std::string& raw_frame) {
        internal::ParsedSessionFrame parsed;
        ErrorCode err_code = ErrorCode::InvalidRequest;
        nlohmann::json err_id;
        std::string err_msg;
        if (!internal::try_parse_session_frame(raw_frame, parsed, err_code, err_id, err_msg)) {
            session->enqueue_response(internal::build_error_response(err_id, err_code, err_msg),
                                      options.max_pending_responses_per_session);
            return;
        }

        if (parsed.method == "$/cancelRequest") {
            if (parsed.params.is_object() && parsed.params.contains("id")) {
                const std::string key = parsed.params["id"].dump();
                std::shared_ptr<std::stop_source> src;
                {
                    std::lock_guard lock(session->inflight_mutex);
                    if (auto it = session->inflight_cancels.find(key);
                        it != session->inflight_cancels.end()) {
                        src = it->second;
                    }
                }
                if (src)
                    src->request_stop();
            }
            return;
        }

        if (!parsed.wire_id.has_value()) {
            return;
        }
        const nlohmann::json wire_id = *parsed.wire_id;
        const std::string wire_key = parsed.wire_id_key;

        auto stop_src = std::make_shared<std::stop_source>();
        {
            std::lock_guard lock(session->inflight_mutex);
            if (session->closed.load())
                return;
            if (!session->inflight_cancels.emplace(wire_key, stop_src).second) {
                session->enqueue_response(
                    internal::build_error_response(wire_id, ErrorCode::InvalidRequest,
                                                   "重複する実行中リクエスト id '" + wire_key +
                                                       "' が指定されました。"),
                    options.max_pending_responses_per_session);
                return;
            }
        }

        const std::uint64_t req_id = next_req_id.fetch_add(1);
        const bool bypass = parsed.method == "rpc.ping" || parsed.method == "rpc.shm.alloc" ||
                            parsed.method == "rpc.shm.release";
        const bool is_write =
            parsed.method == "rpc.batch_transaction" || parsed.method == "rpc.tx.begin" ||
            parsed.method == "rpc.tx.commit" || parsed.method == "rpc.tx.rollback" ||
            (methods.contains(parsed.method) && !methods.at(parsed.method).is_query);

        // ゲートチケットをフレーム受信スレッド上で同期発行してパイプライン FIFO 順序を保証する。
        auto ticket_ptr = std::make_shared<internal::ExecutionGate::Ticket>();
        if (!bypass) {
            *ticket_ptr =
                gate.enqueue(is_write, session->session_id, /*bypass_interactive_tx_wait=*/false);
        }

        spawn_worker([this, session, parsed = std::move(parsed), wire_id, wire_key, req_id, bypass,
                      stop_src, ticket_ptr]() mutable {
            const std::uint64_t req_timer_id = deadline_scheduler.schedule(
                options.request_timeout, [stop_src]() { stop_src->request_stop(); });
            struct ReqTimerGuard {
                DeadlineScheduler* sched;
                std::uint64_t id;
                ~ReqTimerGuard() { sched->cancel(id); }
            } req_timer_guard{&deadline_scheduler, req_timer_id};
            auto finish = [&]() {
                std::lock_guard lock(session->inflight_mutex);
                session->inflight_cancels.erase(wire_key);
            };
            std::uint64_t paused_tx_id = 0;
            try {
                if (!bypass) {
                    if (!ticket_ptr->wait(stop_src->get_token())) {
                        session->enqueue_response(
                            internal::build_error_response(wire_id, ErrorCode::OperationCancelled,
                                                           "リクエストはキャンセルされました。"),
                            options.max_pending_responses_per_session);
                        finish();
                        return;
                    }
                    tx.rollback_expired_on_gate(
                        [this](std::uint64_t sid) -> internal::SessionTxState* {
                            auto s = find_session(sid);
                            return s ? &s->tx_state : nullptr;
                        });
                    paused_tx_id = tx.pause_timer_if_owner(session->session_id);
                }

                nlohmann::json result;
                if (parsed.method == "rpc.ping") {
                    result = build_handshake_result();
                } else if (parsed.method == "rpc.shm.alloc") {
                    result = handle_shm_alloc(session->session_id, parsed.params);
                    tx.touch_timer_if_owner(session->session_id);
                } else if (parsed.method == "rpc.shm.release") {
                    result = handle_shm_release(session->session_id, parsed.params);
                    tx.touch_timer_if_owner(session->session_id);
                } else if (parsed.method == "rpc.batch_transaction") {
                    tx.ensure_no_stale_interactive_tx(session->session_id, session->tx_state,
                                                      parsed.tx_id);
                    result = tx.handle_batch(session->session_id, req_id, parsed.params,
                                             stop_src->get_token());
                } else if (parsed.method == "rpc.tx.begin") {
                    result =
                        tx.handle_tx_begin(session->session_id, session->tx_state, parsed.params);
                } else if (parsed.method == "rpc.tx.commit") {
                    result =
                        tx.handle_tx_commit(session->session_id, session->tx_state, parsed.tx_id);
                } else if (parsed.method == "rpc.tx.rollback") {
                    result =
                        tx.handle_tx_rollback(session->session_id, session->tx_state, parsed.tx_id);
                } else {
                    tx.ensure_no_stale_interactive_tx(session->session_id, session->tx_state,
                                                      parsed.tx_id);
                    auto it = methods.find(parsed.method);
                    if (it == methods.end()) {
                        throw RpcException(ErrorCode::MethodNotFound,
                                           "未知のメソッド: '" + parsed.method + "'");
                    }
                    auto [active_tx_id, tracker] = tx.active_context();
                    result =
                        invoke_method(it->second, session->session_id, req_id, wire_id,
                                      active_tx_id, parsed.params, stop_src->get_token(), tracker);
                }

                if (stop_src->stop_requested()) {
                    session->enqueue_response(
                        internal::build_error_response(wire_id, ErrorCode::OperationCancelled,
                                                       "リクエストはキャンセルされました。"),
                        options.max_pending_responses_per_session);
                } else {
                    session->enqueue_response(internal::build_ok_response(wire_id, result),
                                              options.max_pending_responses_per_session);
                }
            } catch (const RpcException& ex) {
                session->enqueue_response(
                    internal::build_error_response(wire_id, ex.code(), ex.rpc_message(), ex.data()),
                    options.max_pending_responses_per_session);
            } catch (const std::exception& ex) {
                const std::string msg = options.include_exception_details
                                            ? ex.what()
                                            : "ホスト内部でエラーが発生しました。";
                session->enqueue_response(
                    internal::build_error_response(wire_id, ErrorCode::InternalError, msg),
                    options.max_pending_responses_per_session);
            } catch (...) {
                const std::string msg = options.include_exception_details
                                            ? "ホスト内部で非標準例外が発生しました。"
                                            : "ホスト内部でエラーが発生しました。";
                session->enqueue_response(
                    internal::build_error_response(wire_id, ErrorCode::InternalError, msg),
                    options.max_pending_responses_per_session);
            }
            if (paused_tx_id != 0) {
                tx.resume_timer_if_owner(session->session_id, paused_tx_id);
            }
            ticket_ptr->release();
            finish();
        });
    }

    void reject_handshake(const std::shared_ptr<ClientSession>& session, std::string frame) {
        session->enqueue_response(std::move(frame), options.max_pending_responses_per_session);
        session->wait_outbound_drained(std::chrono::milliseconds(250));
        // Win32 Named Pipe でクライアントの ReadFile 前に DisconnectNamedPipe されないよう
        // 短時間だけ切断または EOF を待つ。
        const std::uint64_t close_timer = deadline_scheduler.schedule(
            std::chrono::milliseconds(100), [session]() { session->close(); });
        char discard[64];
        (void)session->conn->read_some(discard, sizeof(discard));
        deadline_scheduler.cancel(close_timer);
        session->close();
    }

    void run_session(const std::shared_ptr<ClientSession>& session) {
        session->writer_thread = std::thread([session]() {
            while (true) {
                OutboundItem item;
                {
                    std::unique_lock lock(session->out_mutex);
                    session->out_cv.wait(
                        lock, [&]() { return !session->outbound.empty() || session->out_done; });
                    if (session->outbound.empty()) {
                        break;
                    }
                    item = std::move(session->outbound.front());
                    session->outbound.pop_front();
                    session->writer_busy = true;
                    if (item.is_notification && session->buffered_notifications > 0) {
                        --session->buffered_notifications;
                    } else if (!item.is_notification && session->pending_responses > 0) {
                        --session->pending_responses;
                    }
                }
                if (!session->conn->write_all(item.frame.data(), item.frame.size())) {
                    {
                        std::lock_guard lock(session->out_mutex);
                        session->writer_busy = false;
                        session->drain_cv.notify_all();
                    }
                    session->close();
                    break;
                }
                {
                    std::lock_guard lock(session->out_mutex);
                    session->writer_busy = false;
                    if (session->outbound.empty()) {
                        session->drain_cv.notify_all();
                    }
                }
            }
            session->drain_cv.notify_all();
        });

        std::string buf;
        std::string body;
        std::string err;
        auto read_fn = [session](char* dst, std::size_t max_b) {
            return session->conn->read_some(dst, max_b);
        };

        // 最初のフレームは必須 rpc.handshake（handshake_timeout 監視 + 定数時間トークン照合）。
        bool hs_frame_ok = false;
        {
            const std::uint64_t hs_timer_id = deadline_scheduler.schedule(
                options.handshake_timeout, [session]() { session->close(); });
            hs_frame_ok =
                internal::read_lsp_frame(read_fn, buf, options.max_frame_bytes, body, err);
            deadline_scheduler.cancel(hs_timer_id);
        }
        if (!hs_frame_ok) {
            session->close();
        } else {
            internal::ParsedSessionFrame hs;
            ErrorCode err_code = ErrorCode::InvalidRequest;
            nlohmann::json err_id;
            std::string err_msg;
            if (!internal::try_parse_session_frame(body, hs, err_code, err_id, err_msg)) {
                const ErrorCode resp_code = (err_code == ErrorCode::ParseError)
                                                ? ErrorCode::ParseError
                                                : ErrorCode::Unauthorized;
                reject_handshake(session,
                                 internal::build_error_response(err_id, resp_code, err_msg));
            } else if (hs.method != "rpc.handshake" || !hs.wire_id.has_value()) {
                reject_handshake(session, internal::build_error_response(
                                              hs.wire_id.value_or(nlohmann::json(nullptr)),
                                              ErrorCode::Unauthorized,
                                              "最初に rpc.handshake を実行してください。"));
            } else {
                const std::string token =
                    hs.params.is_object() ? hs.params.value("token", "") : std::string{};
                if (!internal::constant_time_equals(token, auth_token)) {
                    reject_handshake(session, internal::build_error_response(
                                                  *hs.wire_id, ErrorCode::Unauthorized,
                                                  "認証トークンが一致しません。"));
                } else {
                    const std::size_t prev = auth_session_count.fetch_add(1);
                    if (options.max_concurrent_sessions > 0 &&
                        prev >= options.max_concurrent_sessions) {
                        auth_session_count.fetch_sub(1);
                        reject_handshake(session, internal::build_error_response(
                                                      *hs.wire_id, ErrorCode::Unauthorized,
                                                      "同時接続セッション数の上限に達しました。"));
                    } else {
                        session->authenticated.store(true);
                        session->enqueue_response(
                            internal::build_ok_response(*hs.wire_id, build_handshake_result()),
                            options.max_pending_responses_per_session);
                        while (!session->closed.load() && !stopping.load()) {
                            if (!internal::read_lsp_frame(read_fn, buf, options.max_frame_bytes,
                                                          body, err)) {
                                break;
                            }
                            process_frame(session, body);
                        }
                    }
                }
            }
        }

        session->close();
        if (session->writer_thread.joinable()) {
            session->writer_thread.join();
        }
        cleanup_session(session);
    }

    void cleanup_session(const std::shared_ptr<ClientSession>& session) {
        {
            std::lock_guard lock(sessions_mutex);
            sessions.erase(session->session_id);
        }
        if (session->authenticated.load()) {
            auth_session_count.fetch_sub(1);
        }
        auto [owner, active_tx] = gate.interactive_tx();
        if (owner.has_value() && *owner == session->session_id) {
            tx.force_rollback(session->session_id, active_tx, /*mark_timed_out=*/false,
                              &session->tx_state);
        }
        shm.release_session_leases(session->session_id);
        if (options.on_session_closed) {
            try {
                options.on_session_closed(session->session_id);
            } catch (...) {
            }
        }
    }

    void start() {
        if (started.exchange(true)) {
            throw VivariumException("Host は既に起動しています。");
        }
        listener = internal::create_ipc_listener(schema.package_name, options.custom_endpoint,
                                                 options.xdg_runtime_dir);
        endpoint = listener->endpoint();
        if (options.enable_session_discovery) {
            session_file_path = internal::write_session_file(
                options.session_discovery_base_dir, schema.app_folder, instance_id,
                schema.package_name, endpoint, auth_token, options.window_title);
        }
        accept_thread = std::thread([this]() {
            while (!stopping.load()) {
                auto conn = listener->accept();
                if (!conn) {
                    break;
                }
                auto session = std::make_shared<ClientSession>();
                session->session_id = next_session_id.fetch_add(1);
                session->conn = std::move(conn);
                shm.register_session(session->session_id);
                auto done = std::make_shared<std::atomic<bool>>(false);
                {
                    std::lock_guard lock(sessions_mutex);
                    for (auto it = session_threads.begin(); it != session_threads.end();) {
                        if (it->done->load(std::memory_order_acquire)) {
                            if (it->thread.joinable()) {
                                it->thread.join();
                            }
                            it = session_threads.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    if (stopping.load()) {
                        shm.release_session_leases(session->session_id);
                        session->close();
                        break;
                    }
                    sessions.emplace(session->session_id, session);
                    session_threads.push_back(WorkerSlot{
                        std::thread([this, session, done]() {
                            try {
                                run_session(session);
                            } catch (...) {
                            }
                            done->store(true, std::memory_order_release);
                        }),
                        done,
                    });
                }
            }
        });
    }

    void stop() {
        if (stopping.exchange(true)) {
            return;
        }
        // UI スレッド上から stop() / ~Host() が呼ばれてもデッドロックしないよう先に待機を解除する。
        abort_pending_ui_waits();
        internal::delete_session_file(session_file_path);
        session_file_path.clear();

        {
            std::lock_guard lock(scripts_mutex);
            for (auto& [_, s] : active_scripts)
                s->cancel();
            active_scripts.clear();
        }
        if (listener) {
            listener->close();
        }
        if (accept_thread.joinable()) {
            accept_thread.join();
        }
        std::vector<std::shared_ptr<ClientSession>> copy;
        std::vector<WorkerSlot> sthreads;
        {
            std::lock_guard lock(sessions_mutex);
            for (auto& [_, s] : sessions)
                copy.push_back(s);
            sthreads.swap(session_threads);
        }
        for (const auto& s : copy)
            s->close();
        for (auto& slot : sthreads) {
            if (slot.thread.joinable())
                slot.thread.join();
        }
        deadline_scheduler.shutdown();
        worker_pool.shutdown();
        // watchdog が実行中の rollback() 完了まで確実に待ってから戻る。
        tx.shutdown();
    }
};

// --- Host 公開メソッド ---

Host::Host(const Contract& contract, HostOptions options, TransactionHandler* transaction_handler)
    : impl_(std::make_unique<Impl>(contract, std::move(options), transaction_handler)) {
}

Host::~Host() = default;

void Host::start() {
    impl_->start();
}
void Host::stop() {
    impl_->stop();
}
const std::string& Host::endpoint() const noexcept {
    return impl_->endpoint;
}
const std::string& Host::auth_token() const noexcept {
    return impl_->auth_token;
}
const std::string& Host::instance_id() const noexcept {
    return impl_->instance_id;
}
const std::string& Host::session_file_path() const noexcept {
    return impl_->session_file_path;
}
SharedMemoryManager& Host::shared_memory() noexcept {
    return impl_->shm;
}

void Host::publish_event_json(std::string_view topic, const nlohmann::json& payload) {
    const std::string frame = internal::build_event_notification(topic, payload);
    std::vector<std::shared_ptr<Impl::ClientSession>> copy;
    {
        std::lock_guard lock(impl_->sessions_mutex);
        for (auto& [_, s] : impl_->sessions) {
            if (s->authenticated.load())
                copy.push_back(s);
        }
    }
    for (const auto& s : copy) {
        s->enqueue_notification(frame, impl_->options.max_buffered_notifications_per_session);
    }
}

SharedBlob Host::alloc_blob(std::int64_t byte_length, bool client_read_only,
                            std::uint64_t owner_session_id) {
    return impl_->shm.alloc_blob(byte_length, client_read_only, owner_session_id);
}

SharedBlob Host::pin_blob(const BlobRef& ref) {
    return impl_->shm.pin_blob(ref);
}

bool Host::release_lease(const std::string& lease_id) {
    return impl_->shm.release_lease(lease_id, 0, /*enforce_owner=*/false);
}

std::uint64_t Host::spawn_script(const ScriptOptions& options) {
    if (!impl_->started.load()) {
        throw VivariumException("spawn_script() 前に start() を呼び出してください。");
    }
    const std::uint64_t sid = impl_->next_script_id.fetch_add(1);
    auto script = internal::ActiveScript::start(sid, options, impl_->schema.env_prefix,
                                                impl_->endpoint, impl_->auth_token);
    std::lock_guard lock(impl_->scripts_mutex);
    impl_->reap_finished_scripts_locked();
    impl_->active_scripts.emplace(sid, std::move(script));
    return sid;
}

void Host::kill_script(std::uint64_t script_id) {
    std::shared_ptr<internal::ActiveScript> script;
    {
        std::lock_guard lock(impl_->scripts_mutex);
        impl_->reap_finished_scripts_locked();
        if (auto it = impl_->active_scripts.find(script_id); it != impl_->active_scripts.end()) {
            script = std::move(it->second);
            impl_->active_scripts.erase(it);
        }
    }
    if (script)
        script->cancel();
}

ScriptResult Host::run_script(const ScriptOptions& options, std::stop_token stop_token) {
    if (!impl_->started.load()) {
        throw VivariumException("run_script() 前に start() を呼び出してください。");
    }
    const std::uint64_t sid = impl_->next_script_id.fetch_add(1);
    auto script =
        internal::ActiveScript::start(sid, options, impl_->schema.env_prefix, impl_->endpoint,
                                      impl_->auth_token, std::move(stop_token));
    {
        std::lock_guard lock(impl_->scripts_mutex);
        impl_->reap_finished_scripts_locked();
        impl_->active_scripts.emplace(sid, script);
    }
    ScriptResult res = script->wait();
    {
        std::lock_guard lock(impl_->scripts_mutex);
        impl_->active_scripts.erase(sid);
    }
    return res;
}

ScriptResult Host::stream_script(const ScriptOptions& options,
                                 std::function<void(const ScriptOutputLine&)> on_line,
                                 std::stop_token stop_token) {
    ScriptOptions cloned = options;
    auto orig = options.on_output;
    cloned.on_output = [orig, on_line = std::move(on_line)](const ScriptOutputLine& line) {
        if (on_line)
            on_line(line);
        if (orig)
            orig(line);
    };
    return run_script(cloned, std::move(stop_token));
}

} // namespace vivarium
