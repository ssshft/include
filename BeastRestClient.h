// BeastRestClient.h
//
// 异步 REST 客户端 (HFT-grade 优化版):
//
//   1. 异步 API (async_request),只回调,不阻塞
//   2. 预建连接池 (max_connections),持久 keep-alive 复用 TCP+TLS
//   3. 单 worker 线程驱动 io_context,所有 async callback 在 worker 线程触发
//   4. 单生产者契约:async_request 必须从同一线程调用 (SPSC queue),无锁
//   5. 失败连接自动后台重连,不影响其他连接
//
// HFT 优化:
//   - 用 SPSC return queue 取代 boost::object_pool (无隐藏锁)
//   - DNS resolve 仅一次,所有连接共享 endpoints
//   - 并行 establish (8 线程同时握手), 启动时间从 ~2s 降到 ~250ms
//   - pause spin 取代 sleep_for, 唤醒立即
//   - http::request 内联在 Connection 里,无 per-request 分配
//
// 使用契约:
//   - **async_request 只允许从 1 个线程调用** (策略线程)
//   - **callback 在 worker 线程执行**, 用户自己保证 callback 内部线程安全
//
// 示例:
//   net::HttpConfig cfg{.host = "api.binance.com", .max_connections = 32};
//   auto client = std::make_shared<net::RestClient>(cfg);
//   client->set_default_header("X-MBX-APIKEY", api_key);
//   client->async_request(http::verb::post, "/api/v3/order", form_body,
//                         "application/x-www-form-urlencoded",
//                         [](auto ec, auto resp) {
//                             if (!ec) handle_response(resp);
//                         });

// HttpResponse
// resp.status_code   HTTP 状态码(200/400/404); 0表示请求未发出
// resp.body      响应体，使用json解析
// resp.rtt_ns     端到端延迟(含网络RTT)
// ec 不为空： 传输层错误(网络断 / TLS失败 / 超时 / queue满 / pool满 / 无idle conn)
// ec 为空 + status_code = 2xx 业务成功
// ec 为空 + status_code = 4xx/5xx 业务被拒，resp..body里有交易所的错误JSON


#pragma once

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/lockfree/spsc_queue.hpp>
#include <algorithm>
#include <system_error>
#include <atomic>
#include <cassert>
#include <chrono>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
  #include <immintrin.h>
  #define BTS_REST_PAUSE() _mm_pause()
#else
  #define BTS_REST_PAUSE() ((void)0)
#endif

#ifdef __linux__
  #include <pthread.h>
  #include <sched.h>
#endif

namespace net {

    namespace beast = boost::beast;
    namespace http  = beast::http;
    namespace asio  = boost::asio;
    namespace ssl   = asio::ssl;
    using tcp = asio::ip::tcp;

    // ========================================================================
    // 数据结构
    // ========================================================================


    struct IdleRing {
        explicit IdleRing(size_t max_conn) {
            size_t cap = 1;
            while (cap < max_conn + 1) {
                cap <<= 1;
            }

            buf_.resize(cap);
            mask_ = cap - 1;
        }

        bool empty() const noexcept {
            return head_ == tail_;
        }

        size_t size() const noexcept {
            return (tail_ - head_) & mask_;
        }

        void push(size_t v) noexcept {
            buf_[tail_ & mask_] = v;
            ++tail_;
        }

        size_t pop_front() noexcept {
            size_t v = buf_[head_ & mask_];
            ++head_;
            return v;
        }

    private:
        std::vector<size_t> buf_;
        size_t mask_ = 0;
        size_t head_ = 0;
        size_t tail_ = 0;
    };


    struct HttpResponse {
        int         status_code = 0;
        std::string body;
        int64_t     rtt_ns = 0;
    };

    using HttpCallback = std::function<void(boost::system::error_code, HttpResponse)>;

    struct RestClientConfig {
        std::string host;
        uint16_t    port = 443;
        bool        use_tls = true;
        bool        verify_peer = false;
        // 交易所 REST 速率上限典型 20-50 req/s, RTT 50-100ms,
        // 稳态并发 ≈ rate * RTT 一般 < 8, 8 个连接 + keep-alive 已远超需求。
        // 大并发还会触发交易所"connection attempts / IP"上限 (Binance 300/5min)。
        // 真要更高吞吐再调大, 不要按 "越多越好" 思维设置。
        size_t      max_connections = 8;
        // queue 容量只需略大于 max_connections (SPSC 主要靠 pool 兜底背压)
        size_t      request_queue_capacity = 256;
        // 启动时并行建连的线程数 (8 conns 用不到 8 线程, min(4, max_connections))
        size_t      parallel_establish_threads = 4;
        // worker 线程绑核 (-1 = 不绑)
        int         cpu_core = -1;
        // worker 空闲时的睡眠时长 (µs), 决定 "没有请求时这个线程烧不烧核"。
        //   0  = HFT 模式: 64×pause + yield, 完全不睡。注意 yield() 在无其他可运行任务时
        //        会立刻返回, 实测仍占满一核 (99.5%), 所以这一档是 "拿一颗核换最低延迟"。
        //   >0 = 低功耗模式: 直接 sleep。代价是请求延迟最多增加该值 (在途请求 poll() 返回 0,
        //        也走空闲分支, 所以响应回调同样被推迟), 对不关心延时的调用方才设。
        int         idle_sleep_us = 0;
        // **整个请求** (write+read 总和) 的 RTT 预算 (0 = 不开)
        // 注意:不是 per-op, 而是端到端总预算。HFT 倾向严格上限。
        int         request_timeout_ms = 30'000;
        // 池大小:**硬上限**, 用满后 async_request 立即 fast-fail。
        // 设为 max_connections * 4 ~ 8 即可 (在线 ≤ max_connections, 余量给归还流水)。
        size_t      request_pool_size = 64;

        // keep-alive 主动关闭阈值(ms): idle中的conn空闲超过该时长，woker主动关掉并触发async重连，防止撞交易所服务端FIN后的stale-keepalive EOF
        // binance/okx/bybit/gateio 服务端keep-alive ~30s，建议设置25s
        // 0 = 关闭
        int idle_close_after_ms = 0;

        // ★ 新增: 响应体最大字节数 (默认 8MB)。
        // 超过此值 → async_read 回调返回 body_limit 错误。
        uint64_t    max_response_body_bytes = 8ull * 1024 * 1024;
    };

    // ========================================================================
    // RequestPool: 单生产单消费 freelist, 替代 boost::object_pool
    //   - alloc() 只在 caller 线程调用
    //   - free_from_worker() 只在 worker 线程调用 (push 到 SPSC return queue)
    //   - free_from_caller() 只在 caller 线程调用 (queue-full 路径, 直接归还本地)
    //   - alloc() 会先 drain return_queue, 把 worker 归还的对象拿回本地复用
    //
    // 不变量 (**硬上限 + sizing 保证 push 永不失败**):
    //   - 池在构造时一次性预分配 fixed_size 个 Request, 运行期不再 new
    //   - alloc() 用尽时返回 nullptr, 由 caller fast-fail
    //   - return_queue 容量 = fixed_size + 32 > 任何时刻 in-pool 的最大值,
    //     所以 free_from_worker 的 push 数学上不可能失败
    //   - debug 下 assert; release 信任不变量, push 不查返回值
    // ========================================================================

    struct Request {
        http::verb  method = http::verb::get;
        std::string path;
        std::string body;
        std::string content_type;
        // gate 每次都要改变sign/timestamp
        std::vector<std::pair<std::string, std::string>> extra_headers;
        HttpCallback callback;
        std::chrono::steady_clock::time_point start_time;
        Request* next_free = nullptr;
    };

    class RequestPool {
    public:
        explicit RequestPool(size_t fixed_size = 1024)
            : return_queue_(fixed_size + 32)
            , capacity_(fixed_size)
        {
            all_.reserve(fixed_size);
            for (size_t i = 0; i < fixed_size; ++i) {
                auto r = std::make_unique<Request>();
                r->next_free = head_local_;
                head_local_ = r.get();
                all_.push_back(std::move(r));
            }
        }

        ~RequestPool() = default;

        RequestPool(const RequestPool&) = delete;
        RequestPool& operator=(const RequestPool&) = delete;

        // caller 线程调用; 池满返回 nullptr (caller 必须 fast-fail)
        Request* alloc() noexcept {
            // 1. 先 drain worker 归还的 (一次性把累积的拿回来, 摊销开销)
            Request* freed;
            while (return_queue_.pop(freed)) {
                freed->next_free = head_local_;
                head_local_ = freed;
            }
            // 2. 从 local list 取
            if (head_local_) {
                auto* r = head_local_;
                head_local_ = r->next_free;
                r->next_free = nullptr;
                return r;
            }
            // 3. 用完 → fast-fail
            return nullptr;
        }

        // worker 线程调用 (callback 完成后归还)
        // sizing 保证 push 永远成功 (return_queue 容量 = capacity + 32 > 任意时刻 queued_returns)。
        // release build 信任不变量, 不查返回; debug build assert 一下做 sanity check。
        void free_from_worker(Request* r) noexcept {
            reset(r);
#ifndef NDEBUG
            bool ok = return_queue_.push(r);
            assert(ok && "RequestPool::return_queue full — sizing invariant violated");
#else
            return_queue_.push(r);
#endif
        }

        // caller 线程调用 (queue 满 / 池空时回调后, 同线程归还)
        void free_from_caller(Request* r) noexcept {
            reset(r);
            r->next_free = head_local_;
            head_local_ = r;
        }

        size_t capacity() const noexcept { return capacity_; }

    private:
        static void reset(Request* r) noexcept {
            r->method = http::verb::get;
            r->path.clear();
            r->body.clear();
            r->content_type.clear();
            r->extra_headers.clear();
            r->callback = nullptr;
            r->next_free = nullptr;
        }

        Request* head_local_ = nullptr;                      // caller-only LIFO
        boost::lockfree::spsc_queue<Request*>  return_queue_;
        std::vector<std::unique_ptr<Request>>   all_;
        size_t                                  capacity_;
    };

    // ========================================================================
    // RestClient
    // ========================================================================

    class RestClient : public std::enable_shared_from_this<RestClient> {
    public:
        explicit RestClient(RestClientConfig cfg)
            : cfg_(validate_and_normalize(std::move(cfg)))
            , ioc_()
            , work_guard_(asio::make_work_guard(ioc_))
            , ssl_ctx_(ssl::context::tls_client)
            , req_queue_(cfg_.request_queue_capacity)
            , req_pool_(cfg_.request_pool_size)
            , stop_(false)
            , idle_indices_(cfg.max_connections)
        {
            if (cfg_.verify_peer) {
                ssl_ctx_.set_default_verify_paths();
                ssl_ctx_.set_verify_mode(ssl::verify_peer);
            } else {
                ssl_ctx_.set_verify_mode(ssl::verify_none);
            }

            // ---- 1. DNS resolve 一次, 所有 conn 共享 ----
            {
                tcp::resolver resolver(ioc_);
                resolved_eps_ = resolver.resolve(cfg_.host, std::to_string(cfg_.port));
            }

            // ---- 2. 预创建 Connection 对象 (不握手, 只构造) ----
            connections_.reserve(cfg_.max_connections);
            for (size_t i = 0; i < cfg_.max_connections; ++i) {
                connections_.push_back(std::make_unique<Connection>(ioc_, ssl_ctx_, cfg_.max_response_body_bytes));  
            }

            // ---- 3. 并行 establish (N 个临时线程同时握手) ----
            parallel_establish_all();

            // ---- 4. 收集成功建连的 idle 索引 ----
            auto init_now = std::chrono::steady_clock::now();
            const auto stagger = std::chrono::milliseconds(cfg_.idle_close_after_ms > 0 ? cfg_.idle_close_after_ms / std::max<size_t>(1, cfg_.max_connections) : 0);
            for (size_t i = 0; i < connections_.size(); ++i) {
                if (!connections_[i]->dead) {
                    connections_[i]->last_release_time = init_now - stagger * i;
                    idle_indices_.push(i);
                }
            }
            idle_count_atomic_.store(idle_indices_.size(), std::memory_order_release);

            worker_ = std::thread([this]() { run(); });
        }

        ~RestClient() {
            // 析构顺序很关键, 不要随意改:
            //   1) stop_ + join worker, 让 worker 退出循环, 之后 io_context 是 dtor 线程独占。
            //      若先 ioc_.stop() 再 join, worker 可能正在 poll() 里, 而 dtor 线程稍后再 poll()
            //      会产生双线程 race (回调里访问 idle_indices_, req_pool_ 都是 worker 私有的)。
            //   2) **drain req_queue_**: worker 没来得及 pop 的 pending 请求, 在这里以
            //      operation_aborted 触发一次 callback。保证 "每个 async_request 的 callback
            //      exactly-once" 契约不被 shutdown 破坏。
            //   3) close 所有 socket → cancel pending async, 进而把 operation_aborted 回调入队。
            //   4) work_guard_.reset() + poll() 在 dtor 线程独占地 drain in-flight 回调。
            stop_.store(true, std::memory_order_release);
            if (worker_.joinable()) worker_.join();

            // (2) 兜底 pending 请求 — worker 已退, 此处 dtor 线程是唯一的 SPSC consumer。
            {
                Request* pending = nullptr;
                boost::system::error_code abort_ec(boost::asio::error::operation_aborted, boost::asio::error::get_system_category());
                while (req_queue_.pop(pending)) {
                    try {
                        HttpResponse resp;
                        pending->callback(abort_ec, std::move(resp));
                    } catch (...) {
                        // 用户 callback 抛了, 咽掉; shutdown 路径不能被单个用户 bug 卡死
                    }
                    // free_from_caller 而非 _worker: 此刻 worker 不在, dtor 线程扮演 caller。
                    // 调用会通过 reset(r) 把 callback std::function 析构掉, 释放捕获资源。
                    req_pool_.free_from_caller(pending);
                    total_err_.fetch_add(1, std::memory_order_relaxed);
                }
            }

            // (3) 关 fd + cancel in-flight async → 触发其 callback 入 ioc 队列
            for (auto& c : connections_) c->close();

            // (4) drain in-flight 回调 (write/read/connect/handshake 都以 op_aborted 完成)
            work_guard_.reset();
            boost::system::error_code ec;
            while (ioc_.poll(ec) > 0) {}
            // 至此所有"已提交的 async_request"都拿到了 exactly-once 的 callback,
            // 后续成员析构链不会再触发任何 user callback。
        }

        RestClient(const RestClient&) = delete;
        RestClient& operator=(const RestClient&) = delete;

        // 单生产者契约:必须从同一线程调用
        void async_request(http::verb method,
                           std::string path,
                           std::string body,
                           std::string content_type,
                           HttpCallback callback)
        {
            async_request(method, std::move(path), std::move(body), std::move(content_type), {}, std::move(callback));
        }

        // extra_headers 会覆盖 default_headers
        void async_request(http::verb method,
                           std::string path,
                           std::string body,
                           std::string content_type,
                           std::vector<std::pair<std::string, std::string>> extra_headers,
                           HttpCallback callback)
        {
            Request* req = req_pool_.alloc();
            if (!req) {
                // 池满 → 立即在 caller 线程回调 fast-fail。
                // 用户契约: callback 不抛。若违约属于用户 bug, 不在 hot path 兜底。
                HttpResponse resp;
                boost::system::error_code ec(static_cast<int>(std::errc::no_buffer_space),
                                             boost::system::system_category());
                callback(ec, std::move(resp));
                total_err_.fetch_add(1, std::memory_order_relaxed);
                return;
            }

            req->method       = method;
            req->path         = std::move(path);
            req->body         = std::move(body);
            req->content_type = std::move(content_type);
            req->extra_headers = std::move(extra_headers);
            req->callback     = std::move(callback);
            req->start_time   = std::chrono::steady_clock::now();

            if (!req_queue_.push(req)) {
                // queue 满 → 立即在 caller 线程回调
                HttpResponse resp;
                boost::system::error_code ec(static_cast<int>(std::errc::no_stream_resources),
                                             boost::system::system_category());
                req->callback(ec, std::move(resp));
                req_pool_.free_from_caller(req);
                total_err_.fetch_add(1, std::memory_order_relaxed);
            }
        }

        // 设置常驻 header (例如 "X-MBX-APIKEY"). **必须在第一次 async_request 之前调用**,
        // 不是线程安全 (worker 线程的 send_request 会读取 default_headers_)。
        void set_default_header(std::string name, std::string value) {
            default_headers_.emplace_back(std::move(name), std::move(value));
        }

        // ---- 监控 ----
        // idle_count() 跨线程安全 (atomic 维护, idle_indices_ 自身只在 worker 线程读写)
        size_t   idle_count()    const noexcept {
            return idle_count_atomic_.load(std::memory_order_relaxed);
        }
        uint64_t total_sent()    const noexcept { return total_sent_.load(std::memory_order_relaxed); }
        uint64_t total_done()    const noexcept { return total_done_.load(std::memory_order_relaxed); }
        uint64_t total_err()     const noexcept { return total_err_.load(std::memory_order_relaxed); }
        uint64_t total_reconn()  const noexcept { return total_reconn_.load(std::memory_order_relaxed); }

    private:
        // ====================================================================
        // 内部类型
        // ====================================================================

        struct Connection {
            using StreamType = beast::ssl_stream<beast::tcp_stream>;
            using ResponseParser = http::response_parser<http::string_body>;

            std::unique_ptr<StreamType>       stream;
            beast::flat_buffer                buffer;
            std::optional<ResponseParser> response_parser;
            // 内联 http_req 复用, 无 per-req 分配
            http::request<http::string_body>  http_req;
            bool dead = false;
            bool reconnecting = false;   // worker-only; 防止 worker 重复触发 async_reconnect
            uint32_t retry_backoff_ms = 0;   // 上次失败的 backoff 长度; 0 = 首次失败
            std::chrono::steady_clock::time_point next_retry_at;  // 早于此时间禁止 retry

            // 记录上次进入idle池的时间，用于idle_close_after_ms判定stale
            // 只在woker线程读写，无需atomic
            std::chrono::steady_clock::time_point last_release_time;

            Connection(asio::io_context& ioc, ssl::context& ctx, uint64_t body_limit)
                : stream(std::make_unique<StreamType>(ioc, ctx)) {
                response_parser.emplace();
                response_parser->body_limit(body_limit);
            }

            void reset_response(uint64_t body_limit) {
                response_parser.emplace();                    // 析构旧值 + 就地重构造
                response_parser->body_limit(body_limit);
            }

            // 用预 resolve 的 endpoints, 不再 DNS lookup
            bool establish(const tcp::resolver::results_type& eps,
                            const std::string& host, bool use_tls) {
                try {
                    asio::connect(beast::get_lowest_layer(*stream).socket(), eps);

                    // 关 Nagle（TCP_NODELAY）—— 启动期这条同步建连路径也必须设。
                    //   为什么不能只设在 start_reconnect 里：本函数是构造期
                    //     parallel_establish_all() 走的路径，首批连接通常一直活到
                    //     进程退出（idle_close_after_ms 默认不开），漏了这里等于
                    //     生产上绝大多数时间 Nagle 还是开着的。
                    //   用 error_code 重载：本函数外层有 catch，抛异常会被当成
                    //     "建连失败"把连接标 dead，而这只是个性能选项，设不上不该影响可用性。
                    {
                        beast::error_code ndEc;
                        beast::get_lowest_layer(*stream).socket().set_option(tcp::no_delay(true), ndEc);
                    }

                    if (use_tls) {
                        if (!SSL_set_tlsext_host_name(stream->native_handle(), host.c_str()))
                            return false;
                        stream->handshake(ssl::stream_base::client);
                    }
                    dead = false;
                    return true;
                } catch (const std::exception& e) {
                    std::cerr << "[rest] establish error: " << e.what() << std::endl;
                    dead = true;
                    return false;
                }
            }

            // 运行期重连走 RestClient::start_reconnect (async, 不阻塞 worker),
            // 不再提供同步 reestablish。

            void close() noexcept {
                // HFT: 跳过同步 TLS shutdown (asio::ssl::stream::shutdown 会阻塞等
                // peer's close_notify, 浪费一个 RTT, 对端死活我们也不关心), 直接关 fd。
                // peer 看到 TCP RST/FIN, 对交易所完全可接受。
                //
                // 不用 beast::tcp_stream::cancel() (它没有 ec-overload, 而 close() 必须 noexcept):
                //   - expires_never()   关 deadline (后续即使 timer wait 触发, 也是 op_aborted no-op)
                //   - socket.cancel(ec) cancel pending socket async ops (ec-overload, 不抛)
                //   - shutdown + close  发 FIN 然后释放 fd
                beast::error_code ec;
                auto& tcp = beast::get_lowest_layer(*stream);
                tcp.expires_never();
                tcp.socket().cancel(ec);
                tcp.socket().shutdown(asio::ip::tcp::socket::shutdown_both, ec);
                tcp.socket().close(ec);
                dead = true;
            }
        };

        // ====================================================================
        // 并行 establish
        //   - **仅在 RestClient 构造期间调用一次**, 不影响运行期稳定性
        //   - 子线程在函数内 emplace_back 创建, 在末尾 join, 函数返回后无后台残留
        //   - 不同线程写不同 connections_[i] (next_idx 原子分配, 无重叠)
        //   - ssl_ctx_ 共享读, OpenSSL SSL_CTX 在 init 完成后是线程安全的
        //   - 64 个 TLS 握手并行可把启动时间从 ~2s 降到 ~250ms
        //   - 失败的连接打上 dead=true, 后续由 worker 线程的 reconnect_dead_connections() 串行修复
        // ====================================================================

        void parallel_establish_all() {
            const size_t n_thr = std::min<size_t>(
                cfg_.parallel_establish_threads, cfg_.max_connections);
            std::vector<std::thread> ths;
            ths.reserve(n_thr);
            std::atomic<size_t> next_idx{0};

            for (size_t t = 0; t < n_thr; ++t) {
                ths.emplace_back([this, &next_idx]() {
                    for (;;) {
                        size_t i = next_idx.fetch_add(1);
                        if (i >= connections_.size()) return;
                        connections_[i]->establish(resolved_eps_, cfg_.host, cfg_.use_tls);
                    }
                });
            }
            for (auto& t : ths) t.join();
        }

        // ====================================================================
        // worker 主循环 (单线程, 全程无锁)
        // ====================================================================

        void run() {
            if (cfg_.cpu_core >= 0) {
                cpu_set_t cpuset;
                CPU_ZERO(&cpuset);
                CPU_SET(cfg_.cpu_core, &cpuset);
                pthread_setaffinity_np(pthread_self(), sizeof(cpuset), &cpuset);
            }
            auto last_reconnect_check = std::chrono::steady_clock::now();
            auto last_idle_scan = last_reconnect_check;

            while (!stop_.load(std::memory_order_acquire)) {
                bool busy = false;

                // 1. **先**驱动 io_context (callback 释放 conn, idle_indices_ 更新)
                //    这是关键:必须在 dispatch 新请求之前把已完成的 callback 处理掉,
                //    否则刚从 SPSC pop 的请求会因为 idle_indices_ 还是空而 error。
                if (ioc_.poll() > 0) busy = true;

                // 2. **再** drain SPSC 请求队列 (此时 idle conn 已经是最新)
                Request* req = nullptr;
                while (req_queue_.pop(req)) {
                    busy = true;
                    try_dispatch(req);
                }

                // 3. 每 2s 后台修复死连接
                auto now = std::chrono::steady_clock::now();
                if (now - last_reconnect_check > std::chrono::seconds(2)) {
                    reconnect_dead_connections();
                    last_reconnect_check = now;
                }

                // 每1s扫一次idle池，关掉stale conn
                if (cfg_.idle_close_after_ms > 0 && now - last_idle_scan > std::chrono::seconds(1)) {
                    close_stale_idle_connection(now);
                    last_idle_scan = now;
                }


                // 4. 空闲处理
                //    idle_sleep_us == 0: HFT 模式, 不睡, pause + yield (占满一核, 最低延迟)
                //    idle_sleep_us  > 0: 低功耗模式, 直接 sleep。注意 "有请求在途但还没回包" 时
                //                        poll() 也返回 0、busy 也是 false, 会落到这里睡眠,
                //                        所以响应回调同样被推迟 —— 只给告警/监控这类用。
                if (!busy) {
                    if (cfg_.idle_sleep_us > 0) {
                        std::this_thread::sleep_for(std::chrono::microseconds(cfg_.idle_sleep_us));
                    }
                    else {
                        for (int i = 0; i < 64; ++i) BTS_REST_PAUSE();
                        std::this_thread::yield();
                    }
                }
            }
        }

        // ====================================================================
        // 请求派发
        // ====================================================================

        void try_dispatch(Request* req) {
            // FIFO 调度: 从队首取, 队尾归还 → 每个连接被轮换使用, 避免
            //   1) 冷 conn 被交易所/防火墙 keep-alive timeout RST
            //   2) TLS session cache / TCP cwnd 退化
            // N=8 时 erase(begin()) ≈ 一个 cacheline 的 memmove, 可忽略。

            auto now = std::chrono::steady_clock::now();
            const auto max_idle = std::chrono::milliseconds(cfg_.idle_close_after_ms);
            const bool enable_age_check = cfg_.idle_close_after_ms > 0;

            while (!idle_indices_.empty()) {
                size_t idx = idle_indices_.pop_front();
                idle_count_atomic_.fetch_sub(1, std::memory_order_relaxed);
                Connection* conn = connections_[idx].get();
                if (conn->dead) {
                    continue;
                }

                if (enable_age_check && now - conn->last_release_time > max_idle) {
                    conn->dead = true;
                    start_reconnect(idx);
                    continue;
                }

                total_sent_.fetch_add(1, std::memory_order_relaxed);
                send_request(conn, req, idx);
                return;
                
                // dead conn 还在 idle_indices_ 是历史路径残留 (理论上 release 应该过滤掉),
                // 继续找下一个 alive 的
            }
            // 无空闲连接,立即回调错误
            HttpResponse resp;
            boost::system::error_code ec(static_cast<int>(std::errc::no_stream_resources),
                                         boost::system::system_category());
            req->callback(ec, std::move(resp));
            req_pool_.free_from_worker(req);
            total_err_.fetch_add(1, std::memory_order_relaxed);
        }

        void release_connection(size_t idx, bool alive) {
            Connection* conn = connections_[idx].get();
            if (alive && !conn->dead) {
                conn->last_release_time = std::chrono::steady_clock::now();
                idle_indices_.push(idx);
                idle_count_atomic_.fetch_add(1, std::memory_order_relaxed);
            } else {
                conn->dead = true;
                start_reconnect(idx);
            }
        }

        // 主动关掉超过idle_close_after_ms的idle conn, woker单线程调用与派发(try_dispatch)不会race
        void close_stale_idle_connection(std::chrono::steady_clock::time_point now) {
            auto max_idle = std::chrono::milliseconds(cfg_.idle_close_after_ms);
            size_t n = idle_indices_.size();

            // 本秒最多关 1 条: 即使所有 conn 同相老化, 也不会一次掏空 idle 池,
            // 保证 max_connections>=1 时永远至少有一条可用 (除非它也是 dead)。
            size_t closed = 0;
            for (size_t i = 0; i < n; ++i) {
                size_t idx = idle_indices_.pop_front();
                Connection* conn = connections_[idx].get();
                if (conn->dead) {
                    idle_count_atomic_.fetch_sub(1, std::memory_order_relaxed);
                    continue;
                }

                auto age = now - conn->last_release_time;
                if (closed == 0 && age > max_idle) {
                    conn->dead = true;
                    idle_count_atomic_.fetch_sub(1, std::memory_order_relaxed);
                    start_reconnect(idx);
                    ++closed;
                }
                else {
                    idle_indices_.push(idx); // 未过期原样回 tail (保持FIFO)
                }
            }
        }

        // ====================================================================
        // 发送请求 (inline http_req in conn, 无 per-req 分配)
        // ====================================================================

        void send_request(Connection* conn, Request* req, size_t conn_idx) {
            // 重置 http_req:
            //   - base().clear() 会清除**所有 fields + method + target**, 但
            //     **不重置 version 字段**, 所以下面要显式 version(11)
            //   - body().clear() 清掉上次请求体, 保留 string capacity 复用堆
            //   - 后续显式 set 的所有字段 (method/target/host/UA/keep_alive)
            //     都覆盖上次状态, 保证无残留
            conn->http_req.base().clear();
            conn->http_req.body().clear();

            conn->http_req.method(req->method);
            conn->http_req.target(req->path);
            conn->http_req.version(11);
            conn->http_req.set(http::field::host, cfg_.host);
            conn->http_req.set(http::field::user_agent, "bts-rest/1.0");
            conn->http_req.keep_alive(true);

            if (!req->body.empty()) {
                conn->http_req.body() = req->body;
                if (!req->content_type.empty())
                    conn->http_req.set(http::field::content_type, req->content_type);
                conn->http_req.prepare_payload();
            }

            // 应用默认 header (X-MBX-APIKEY 等). 这些 header 已在 base().clear() 中被清除,
            // 所以每次都要重新 set。
            for (auto& kv : default_headers_) {
                conn->http_req.set(kv.first, kv.second);
            }

            for (auto& kv : req->extra_headers) {
                conn->http_req.set(kv.first, kv.second);
            }

            // **整个请求 (write+read) 的总预算**, 不是 per-op。HFT 倾向严格上限。
            // expires_after 只是设 deadline, 不启动定时器; deadline 在下次 async 操作开始时生效。
            // read_response 中不再 reset, 因此 write+read 共享一个总预算。
            if (cfg_.request_timeout_ms > 0) {
                beast::get_lowest_layer(*conn->stream).expires_after(
                    std::chrono::milliseconds(cfg_.request_timeout_ms));
            } else {
                beast::get_lowest_layer(*conn->stream).expires_never();
            }

            auto start = req->start_time;
            http::async_write(*conn->stream, conn->http_req,
                [this, conn, req, conn_idx, start]
                (beast::error_code ec, size_t /*n*/) mutable {
                    if (ec) {
                        HttpResponse resp;
                        resp.rtt_ns = elapsed_ns(start);
                        req->callback(ec, std::move(resp));
                        req_pool_.free_from_worker(req);
                        release_connection(conn_idx, /*alive=*/false);
                        total_err_.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                    read_response(conn, req, conn_idx, start);
                });
        }

        void read_response(Connection* conn, Request* req, size_t conn_idx,
                            std::chrono::steady_clock::time_point start)
        {
            // ★ reset parser 后必须重设 body_limit (赋值 {} 会把 limit 打回默认 1MB)
            conn->reset_response(cfg_.max_response_body_bytes);
            conn->buffer.consume(conn->buffer.size());

            http::async_read(*conn->stream, conn->buffer, *conn->response_parser,   // ★ parser
                [this, conn, req, conn_idx, start]
                (beast::error_code ec, size_t /*n*/) mutable {
                    HttpResponse resp;
                    resp.rtt_ns = elapsed_ns(start);
                    auto& response = conn->response_parser->get();      // ★ 取 response

                    if (ec) {
                        // read 失败时也尽量回填**已接收的** status_code 和 (可能部分的) body,
                        // 例如服务器已经发回 4xx + body 但 TCP 中途断, 或 timeout 但 header 已到。
                        // 上层可以据此做诊断 / 区分"网络出错"和"业务被拒"。
                        // (没收到任何数据时, result_int()==0, body()=="", 等价于留空)
                        resp.status_code = static_cast<int>(response.result_int());
                        resp.body        = std::move(response.body());
                        req->callback(ec, std::move(resp));
                        req_pool_.free_from_worker(req);
                        release_connection(conn_idx, /*alive=*/false);
                        total_err_.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }

                    resp.status_code = static_cast<int>(response.result_int());
                    resp.body        = std::move(response.body());
                    bool alive = !response.need_eof();

                    req->callback(ec, std::move(resp));
                    req_pool_.free_from_worker(req);
                    release_connection(conn_idx, alive);
                    total_done_.fetch_add(1, std::memory_order_relaxed);
                });
        }

        // ====================================================================
        // 死连接后台重连 (**async**, 不阻塞 worker)
        //
        // 原来的 sync establish + handshake 每个连接要 ~200-400ms (TCP 3-way + TLS 3 RTT),
        // 全死时 8 conn = 1.6-3.2s worker 完全卡住, in-flight 回调全部延迟。
        //
        // 现在改成 async_connect + async_handshake, 全部由 worker 自己的 ioc_.poll() 推进,
        // 回调也在 worker 线程触发 → idle_indices_ 修改仍然单线程, 无需锁。
        // 单次 reconnect_dead_connections() 调用只是 kick off, 立刻返回。
        // ====================================================================

        // reconnect 失败时关 fd, 避免 fd 在重试间隔内被无连接 socket 占用。
        // 同时按指数退避推迟下次 retry, 防止 peer 永久不可达时 2s 一发的握手风暴。
        //
        // 变量约定:
        //   retry_backoff_ms = **本次失败之后需要等待的时长** (即"current wait")
        //     - 0 表示从未失败过
        //     - 失败时: 0 → 2s, 否则翻倍, 上限 30s
        //   next_retry_at = now + retry_backoff_ms
        //   成功重连后清零, 下次失败重新从 2s 起步
        //
        // 实际等待序列: 2s → 4s → 8s → 16s → 30s → 30s ...
        void fail_reconnect(Connection* conn) noexcept {
            conn->close();
            conn->reconnecting = false;
            if (conn->retry_backoff_ms == 0) {
                conn->retry_backoff_ms = 2'000;
            } else {
                conn->retry_backoff_ms = std::min<uint32_t>(conn->retry_backoff_ms * 2, 30'000);
            }
            conn->next_retry_at = std::chrono::steady_clock::now()
                                + std::chrono::milliseconds(conn->retry_backoff_ms);
        }

        void mark_reconnected(Connection* conn, size_t idx) noexcept {
            conn->reconnecting = false;
            conn->dead = false;
            conn->retry_backoff_ms = 0;
            conn->next_retry_at = {};
            conn->last_release_time = std::chrono::steady_clock::now();
            idle_indices_.push(idx);
            idle_count_atomic_.fetch_add(1, std::memory_order_relaxed);
            total_reconn_.fetch_add(1, std::memory_order_relaxed);
        }

        void start_reconnect(size_t idx) {
            Connection* conn = connections_[idx].get();
            if (!conn->dead || conn->reconnecting) return;
            if (std::chrono::steady_clock::now() < conn->next_retry_at) return;  // 退避中

            conn->reconnecting = true;
            conn->close();   // 关旧 fd / cancel pending
            conn->stream = std::make_unique<Connection::StreamType>(ioc_, ssl_ctx_);
            conn->buffer.consume(conn->buffer.size());
            conn->reset_response(cfg_.max_response_body_bytes);
            conn->http_req = {};

            // reconnect 期间不要让 request_timeout 误伤 (handshake 可能慢)
            beast::get_lowest_layer(*conn->stream).expires_never();

            asio::async_connect(
                beast::get_lowest_layer(*conn->stream).socket(),
                resolved_eps_,
                [this, conn, idx](beast::error_code ec, const tcp::endpoint&) {
                    if (ec) { fail_reconnect(conn); return; }

                    // 关 Nagle（TCP_NODELAY）。
                    //   为什么必须在这里：socket 是这次 async_connect 新建的，选项不会从上一轮连接继承；
                    //     放在 connect 回调里 = 每条重连上来的连接都设到，且早于第一次请求。
                    //   为什么在 TLS 握手之前：TLS 握手本身是多次小往返，早一步关掉更划算。
                    //   报单/撤单都是几百字节的小 JSON，前一个包没被 ACK 时 Nagle 会把下一个包
                    //     压住等 ACK，和对方的 delayed ACK 撞上能白等几十 ms。
                    //   失败不致命：用 error_code 重载而不是抛异常，也不打日志（本头文件不依赖日志库）；
                    //     真设不上说明不是常规 TCP 传输，连接本身仍然可用。
                    {
                        beast::error_code ndEc;
                        beast::get_lowest_layer(*conn->stream).socket().set_option(tcp::no_delay(true), ndEc);
                    }

                    if (!cfg_.use_tls) { mark_reconnected(conn, idx); return; }

                    // SNI (字符串非空 + SSL 句柄刚 new, 不会失败)
                    SSL_set_tlsext_host_name(conn->stream->native_handle(), cfg_.host.c_str());
                    conn->stream->async_handshake(ssl::stream_base::client,
                        [this, conn, idx](beast::error_code ec2) {
                            if (ec2) { fail_reconnect(conn); return; }
                            mark_reconnected(conn, idx);
                        });
                });
        }

        void reconnect_dead_connections() {
            // dead 状态机保证: dead=true 的 conn 不会出现在 idle_indices_ 里
            // (release_connection 失败时直接置 dead, 不入 idle; reconnect 成功才入 idle)。
            for (size_t i = 0; i < connections_.size(); ++i) {
                Connection* conn = connections_[i].get();
                if (!conn->dead || conn->reconnecting) continue;
                start_reconnect(i);   // 非阻塞: 只发射 async_connect, 立即返回
            }
        }

        static int64_t elapsed_ns(std::chrono::steady_clock::time_point t0) noexcept {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t0).count();
        }

        // 构造期一次性校验 + 自动规整, 避免 0-size 配置出现"沉默假死"客户端,
        // 也避免 pool 比 max_connections 还小这种永远 fast-fail 的配置错误。
        static RestClientConfig validate_and_normalize(RestClientConfig cfg) {
            if (cfg.host.empty())
                throw std::invalid_argument("RestClientConfig.host must be non-empty");
            if (cfg.port == 0)
                throw std::invalid_argument("RestClientConfig.port must be > 0");
            if (cfg.max_connections == 0)
                throw std::invalid_argument("RestClientConfig.max_connections must be > 0");
            if (cfg.request_queue_capacity == 0)
                throw std::invalid_argument("RestClientConfig.request_queue_capacity must be > 0");
            // pool 必须 ≥ max_connections * 2 (在线 + 归还流水), 不够就自动放大
            const size_t min_pool = std::max<size_t>(16, cfg.max_connections * 4);
            if (cfg.request_pool_size < min_pool) cfg.request_pool_size = min_pool;
            if (cfg.parallel_establish_threads == 0) cfg.parallel_establish_threads = 1;
            return cfg;
        }

    private:
        RestClientConfig cfg_;
        asio::io_context ioc_;
        asio::executor_work_guard<asio::io_context::executor_type> work_guard_;
        ssl::context ssl_ctx_;
        tcp::resolver::results_type resolved_eps_;  // DNS 一次, 共享

        boost::lockfree::spsc_queue<Request*> req_queue_;
        RequestPool req_pool_;
        std::atomic<bool> stop_;
        std::thread worker_;

        std::vector<std::unique_ptr<Connection>> connections_;
        IdleRing idle_indices_;
        std::atomic<size_t> idle_count_atomic_{0};  // cross-thread snapshot
        std::vector<std::pair<std::string, std::string>> default_headers_;  // 启动期写入, 运行期只读

        std::atomic<uint64_t> total_sent_{0};
        std::atomic<uint64_t> total_done_{0};
        std::atomic<uint64_t> total_err_{0};
        std::atomic<uint64_t> total_reconn_{0};
    };

} // namespace exchange