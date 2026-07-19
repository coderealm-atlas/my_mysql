#pragma once

#include <boost/asio.hpp>  // IWYU pragma: keep
#include <boost/asio/as_tuple.hpp>
#include <boost/asio/cancel_after.hpp>
#include <boost/asio/ssl.hpp>  // IWYU pragma: keep
#include <boost/json.hpp>      // IWYU pragma: keep
#include <boost/log/core.hpp>
#include <boost/log/expressions.hpp>
#include <boost/log/sources/global_logger_storage.hpp>
#include <boost/log/sources/logger.hpp>
#include <boost/log/sources/record_ostream.hpp>
#include <boost/log/trivial.hpp>
#include <boost/log/utility/setup/common_attributes.hpp>
#include <boost/log/utility/setup/file.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/mysql.hpp>
#include <boost/shared_ptr.hpp>

#include "common_macros.hpp"
#include "io_monad.hpp"
#include "log_stream.hpp"
#include "mysql_base.hpp"
#include "result_monad.hpp"

namespace asio = boost::asio;
namespace logging = boost::log;
namespace trivial = logging::trivial;
namespace logsrc = boost::log::sources;
namespace mysql = boost::mysql;
using tcp = asio::ip::tcp;

namespace monad {

using MysqlSessionState = sql::MysqlSessionState;
using MysqlPoolWrapper = sql::MysqlPoolWrapper;

// Concurrency model:
//  - Each run_query() acquires a pooled connection, runs one statement, returns
//  it.
//  - No attempt is made to serialize queries submitted through the same
//    MonadicMysqlSession instance; they may run concurrently on different
//    pooled connections (subject to pool availability).
//  - There is no session-level transaction continuity or ordering guarantee.
//  - If you need ordered multi-statement workflows or transactions, introduce
//    a dedicated long-lived session variant that holds a single connection and
//    serializes operations (e.g., using a strand) instead of modifying this
//    class.
//  - Logging calls may interleave across threads; IOutput implementation must
//    be thread-safe if higher verbosity levels are enabled.
class MonadicMysqlSession
    : public std::enable_shared_from_this<MonadicMysqlSession> {
  MysqlPoolWrapper& pool_;
  asio::any_io_executor executor_;
  logsrc::severity_logger<trivial::severity_level> lg;
  customio::IOutput& output_;

 public:
  using Factory = std::function<std::shared_ptr<MonadicMysqlSession>()>;
  using QueryResult = MyResult<MysqlSessionState>;
  using QueryAwaitable = asio::awaitable<QueryResult>;
  static inline std::atomic<int> instance_count{0};
  MonadicMysqlSession(MysqlPoolWrapper& pool, customio::IOutput& output)
      : pool_(pool), executor_(pool.get().get_executor()), output_(output) {
    ++instance_count;
    DEBUG_PRINT(
        "[MonadicMysqlSession +] instance_count = " << instance_count.load());
  }

  ~MonadicMysqlSession() {
    --instance_count;
    DEBUG_PRINT(
        "[MonadicMysqlSession -] instance_count = " << instance_count.load());
  }

  asio::any_io_executor get_executor() const { return executor_; }

  QueryAwaitable run_query_awaitable(
      std::string sql, std::chrono::seconds timeout = std::chrono::seconds(5)) {
    auto state_r = co_await acquire_connection_awaitable(timeout);
    if (state_r.is_err()) {
      co_return QueryResult::Err(std::move(state_r.error()));
    }

    auto state = std::move(state_r.value());
    if (state.has_error() || !state.conn.valid()) {
      co_return QueryResult::Ok(std::move(state));
    }

    ActiveConnectionGuard active_guard(pool_);
    co_await initialize_connection_awaitable(state);
    if (!state.has_error()) {
      co_await execute_sql_awaitable(state, sql);
    }
    co_return QueryResult::Ok(std::move(state));
  }

  QueryAwaitable run_query_awaitable(
      std::function<MyResult<std::string>(mysql::pooled_connection&)>
          sql_generator,
      std::chrono::seconds timeout = std::chrono::seconds(5)) {
    auto state_r = co_await acquire_connection_awaitable(timeout);
    if (state_r.is_err()) {
      co_return QueryResult::Err(std::move(state_r.error()));
    }

    auto state = std::move(state_r.value());
    if (state.has_error() || !state.conn.valid()) {
      co_return QueryResult::Err(Error{1, state.error_message()});
    }

    ActiveConnectionGuard active_guard(pool_);
    co_await initialize_connection_awaitable(state);
    if (state.has_error()) {
      co_return QueryResult::Err(state.sql_failed_error());
    }

    auto sql_r = sql_generator(state.conn.get());
    if (sql_r.is_err()) {
      co_return QueryResult::Err(std::move(sql_r.error()));
    }
    co_await execute_sql_awaitable(state, sql_r.value());
    co_return QueryResult::Ok(std::move(state));
  }

  IO<MysqlSessionState> run_query(
      const std::string& sql,
      std::chrono::seconds timeout = std::chrono::seconds(5)) {
    static std::atomic<long long> qid_counter{0};
    long long qid = ++qid_counter;
    // Capture log stream locally to ensure lifetime extends across chained <<
    // operations. There have been intermittent crashes here
    // (RegisterStrongPasswordSucceeds test) indicating a potential lifetime or
    // UB issue when returning temporary LogStream. Defensive: wrap logging in
    // try/catch; logging must never crash query execution path.
    return get_connection(timeout).then(
        [self = shared_from_this(), sql, qid](MysqlSessionState state) mutable {
          if (state.has_error()) {
            return IO<MysqlSessionState>::pure(std::move(state));
          }
          return self->execute_sql(std::move(state), sql);
        });
  }

  IO<MysqlSessionState> run_query(
      std::function<MyResult<std::string>(mysql::pooled_connection&)>
          sql_generator,
      std::chrono::seconds timeout = std::chrono::seconds(5)) {
    static std::atomic<long long> qid_counter{0};
    long long qid = ++qid_counter;
#ifdef BB_MYSQL_VERBOSE
    std::cerr << "[instrument] run_query(gen) ENTER qid=" << qid
              << " timeout=" << timeout.count() << "s" << std::endl;
#endif
    return get_connection(timeout).then(
        [self = shared_from_this(), sql_generator = std::move(sql_generator),
         qid](MysqlSessionState state) mutable {
          if (state.has_error()) {
            return IO<MysqlSessionState>::fail(Error{1, state.error_message()});
          }
          const void* raw_conn_ptr =
              state.conn.valid() ? static_cast<const void*>(&state.conn.get())
                                 : nullptr;
#ifdef BB_MYSQL_VERBOSE
          std::cerr << "[instrument] qid=" << qid
                    << " acquired pooled_connection handle_addr="
                    << raw_conn_ptr << std::endl;
#endif
          auto sql = sql_generator(state.conn.get());
          if (sql.is_err()) {
            return IO<MysqlSessionState>::fail(std::move(sql.error()));
          }
          if (self->output_.debug().is_enabled()) {
            self->output_.debug()
                << "[MonadicMysqlSession][qid=" << qid
                << "] executing SQL on conn_handle_addr=" << raw_conn_ptr
                << ": " << sql.value() << std::endl;
          }
          return self->execute_sql(std::move(state), sql.value());
        });
  }

 private:
  class ActiveConnectionGuard {
   public:
    explicit ActiveConnectionGuard(MysqlPoolWrapper& pool) : pool_(pool) {
      pool_.inc_active();
    }

    ActiveConnectionGuard(const ActiveConnectionGuard&) = delete;
    ActiveConnectionGuard& operator=(const ActiveConnectionGuard&) = delete;

    ~ActiveConnectionGuard() { pool_.dec_active(); }

   private:
    MysqlPoolWrapper& pool_;
  };

  QueryAwaitable acquire_connection_awaitable(std::chrono::seconds timeout) {
    mysql::diagnostics diag;
    auto [ec, conn] = co_await pool_.get().async_get_connection(
        diag, asio::cancel_after(timeout, asio::as_tuple(asio::use_awaitable)));

    MysqlSessionState state;
    state.diag = std::move(diag);
    if (ec) {
      if (ec == mysql::client_errc::no_connection_available) {
        pool_.note_acquire_timeout();
        state.error = asio::error::timed_out;
      } else {
        state.error = ec;
      }
      co_return QueryResult::Ok(std::move(state));
    }

    pool_.note_acquire_success();
    state.conn = MysqlSessionState::TrackedPooledConn(std::move(conn));
    co_return QueryResult::Ok(std::move(state));
  }

  asio::awaitable<void> initialize_connection_awaitable(
      MysqlSessionState& state) {
    mysql::results results;
    mysql::diagnostics diag;
    auto [ec] = co_await state.conn.get()->async_execute(
        "SET time_zone = '+00:00'", results, diag,
        asio::as_tuple(asio::use_awaitable));
    if (ec) {
      state.error = ec;
      state.diag = std::move(diag);
    }
  }

  asio::awaitable<void> execute_sql_awaitable(MysqlSessionState& state,
                                              const std::string& sql) {
    auto [ec] = co_await state.conn.get()->async_execute(
        sql, state.results, state.diag, asio::as_tuple(asio::use_awaitable));
    state.error = ec;
  }

  IO<MysqlSessionState> get_connection(std::chrono::seconds timeout) {
    return IO<MysqlSessionState>([self = shared_from_this(), timeout](auto cb) {
#ifdef BB_MYSQL_VERBOSE
      std::cerr << "[instrument] get_connection IO thunk start timeout="
                << timeout.count() << "s" << std::endl;
#endif
      // watchdog instrumentation to detect stall obtaining connection
      auto done_flag = std::make_shared<std::atomic<bool>>(false);
      auto start_tp = std::make_shared<std::chrono::steady_clock::time_point>(
          std::chrono::steady_clock::now());
      auto watchdog_timer = std::make_shared<asio::steady_timer>(
          self->pool_.get().get_executor());
      auto arm_watchdog = std::make_shared<std::function<void(int)>>();
      std::weak_ptr<std::function<void(int)>> weak_watchdog = arm_watchdog;
      *arm_watchdog = [watchdog_timer, done_flag, start_tp,
                       weak_watchdog](int iter) mutable {
        if (done_flag->load()) return;
        watchdog_timer->expires_after(std::chrono::seconds(1));
        watchdog_timer->async_wait(
            [watchdog_timer, done_flag, start_tp, iter,
             weak_watchdog](const boost::system::error_code& ec) mutable {
              if (done_flag->load() || ec) return;
              auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                                 std::chrono::steady_clock::now() - *start_tp)
                                 .count();
#ifdef BB_MYSQL_VERBOSE
              std::cerr
                  << "[instrument][watchdog] async_get_connection pending iter="
                  << iter << " elapsed=" << elapsed << "s" << std::endl;
#endif
              if (auto locked = weak_watchdog.lock()) {
                (*locked)(iter + 1);
              }
            });
      };
      (*arm_watchdog)(1);
      // Manual timeout implementation (no cancel_after) now that root stall is
      // resolved.
      auto timeout_timer = std::make_shared<asio::steady_timer>(
          self->pool_.get().get_executor());
      auto acquire_diag = std::make_shared<mysql::diagnostics>();
      timeout_timer->expires_after(timeout);
      timeout_timer->async_wait(
          [done_flag, cb, self, timeout_timer, acquire_diag,
           watchdog_timer](const boost::system::error_code& ec) mutable {
            if (done_flag->load()) return;  // already completed
            if (ec) return;                 // cancelled
            BOOST_LOG_SEV(self->lg, trivial::error)
                << "[MonadicMysqlSession] get_connection exceeded timeout"
                << " diag=" << acquire_diag->server_message();
            self->pool_.note_acquire_timeout();
            done_flag->store(true);
            // Cancel watchdog timer to prevent leak
            watchdog_timer->cancel();
            MysqlSessionState state;
            state.error = boost::asio::error::timed_out;
            state.diag = *acquire_diag;
            cb(IO<MysqlSessionState>::IOResult::Ok(std::move(state)));
          });

#ifdef BB_MYSQL_VERBOSE
      std::cerr
          << "[instrument] async_get_connection launching (no artificial delay)"
          << std::endl;
#endif
      self->pool_.get().async_get_connection(
          *acquire_diag,
          [self, cb = std::move(cb), done_flag, timeout_timer, acquire_diag,
           watchdog_timer](boost::system::error_code ec,
                           mysql::pooled_connection conn) mutable {
            if (done_flag->load()) {
              // raced with timeout; release connection immediately if obtained
              if (!ec && conn.valid()) {
#ifdef BB_MYSQL_VERBOSE
                std::cerr << "[instrument][race] connection arrived after "
                             "timeout; releasing"
                          << std::endl;
#endif
              }
              return;  // timeout already delivered
            }
#ifdef BB_MYSQL_VERBOSE
            std::cerr
                << "[instrument] get_connection completion handler invoked ec="
                << (ec ? ec.message() : "OK") << " (immediate path)"
                << std::endl;
#endif
            done_flag->store(true);
            timeout_timer->cancel();
            // Cancel watchdog timer to prevent leak
            watchdog_timer->cancel();
            MysqlSessionState state;
            state.diag = *acquire_diag;
            if (ec) {
              BOOST_LOG_SEV(self->lg, trivial::error)
                  << "[MonadicMysqlSession] async_get_connection error: "
                  << ec.message() << " diag=" << acquire_diag->server_message();
              state.error = ec;
            } else {
              self->pool_.note_acquire_success();
              state.conn =
                  MysqlSessionState::TrackedPooledConn(std::move(conn));
              self->pool_.inc_active();
            }
            if (state.has_error() || !state.conn.valid()) {
              cb(IO<MysqlSessionState>::IOResult::Ok(std::move(state)));
              return;
            }

            // Ensure all session-level time computations (NOW(),
            // CURRENT_TIMESTAMP, date casts, etc.) behave as UTC. This avoids
            // implicit dependence on MySQL server/session timezone.
            auto tz_results = std::make_shared<mysql::results>();
            auto tz_diag = std::make_shared<mysql::diagnostics>();
            state.conn.get()->async_execute(
                "SET time_zone = '+00:00'", *tz_results, *tz_diag,
                [self, cb = std::move(cb), state = std::move(state), tz_results,
                 tz_diag](mysql::error_code tz_ec) mutable {
                  if (tz_ec) {
                    state.error = tz_ec;
                    state.diag = *tz_diag;
                    // get_connection() increments active; release on error.
                    if (state.conn.valid()) {
                      self->pool_.dec_active();
                    }
                  }
                  cb(IO<MysqlSessionState>::IOResult::Ok(std::move(state)));
                });
          });
    });
  }

  IO<MysqlSessionState> execute_sql(MysqlSessionState state,
                                    const std::string& sql) {
    auto state_ptr = std::make_shared<MysqlSessionState>(std::move(state));
#ifdef BB_MYSQL_VERBOSE
    const void* raw_conn_ptr =
        state_ptr->conn.valid()
            ? static_cast<const void*>(&state_ptr->conn.get())
            : nullptr;
    std::cerr << "[instrument] execute_sql start conn_handle_addr="
              << raw_conn_ptr
              << " state_ptr.use_count=" << state_ptr.use_count() << std::endl;
    auto preview = sql.substr(0, 100);
#endif
    return IO<MysqlSessionState>([state_ptr, sql,
                                  self = shared_from_this()](auto cb) {
#ifdef BB_MYSQL_VERBOSE
      const void* raw_conn_ptr_inner =
          state_ptr->conn.valid()
              ? static_cast<const void*>(&state_ptr->conn.get())
              : nullptr;
      std::cerr << "[instrument] execute_sql dispatch conn_handle_addr="
                << raw_conn_ptr_inner
                << " state_ptr.use_count=" << state_ptr.use_count()
                << std::endl;
#endif
      state_ptr->conn.get()->async_execute(
          sql, state_ptr->results, state_ptr->diag,
          [cb = std::move(cb), state_ptr, self](mysql::error_code ec) mutable {
            state_ptr->error = ec;
#ifdef BB_MYSQL_VERBOSE
            const void* raw_conn_ptr_done =
                state_ptr->conn.valid()
                    ? static_cast<const void*>(&state_ptr->conn.get())
                    : nullptr;
            std::cerr << "[instrument] execute_sql completion conn_handle_addr="
                      << raw_conn_ptr_done
                      << " state_ptr.use_count=" << state_ptr.use_count()
                      << std::endl;
            // Only access results metadata if no error; calling size() on a
            // disengaged boost::mysql::results asserts (observed in billing
            // test).
            std::size_t rs_count = 0;
            if (!ec) {
              try {
                rs_count = state_ptr->results.size();
              } catch (const std::exception& ex) {
                self->output_.error() << "[execute_sql] unexpected exception "
                                         "querying results.size(): "
                                      << ex.what();
              }
            } else {
              self->output_.error()
                  << "[execute_sql] completion error ec=" << ec.value()
                  << " msg=" << ec.message()
                  << " diag=" << state_ptr->diag.server_message();
            }
#endif
            if (state_ptr->conn.valid()) {
              self->pool_.dec_active();
            }
            cb(IO<MysqlSessionState>::IOResult::Ok(
                std::move(*state_ptr)));  // move the object back out
          });
    });
  }
};

}  // namespace monad
