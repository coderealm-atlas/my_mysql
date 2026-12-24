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

#if defined(MY_MYSQL_ENFORCE_COROUTINE_API)
#define MY_MYSQL_LEGACY_QUERY_DEPRECATED \
  [[deprecated("Use run_query_awaitable() from coroutine code")]]
#else
#define MY_MYSQL_LEGACY_QUERY_DEPRECATED
#endif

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
    // Results own their data; release the connection before handing them out.
    state.conn = {};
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
    state.conn = {};
    co_return QueryResult::Ok(std::move(state));
  }

  MY_MYSQL_LEGACY_QUERY_DEPRECATED
  IO<MysqlSessionState> run_query(
      const std::string& sql,
      std::chrono::seconds timeout = std::chrono::seconds(5)) {
    auto self = shared_from_this();
    return query_awaitable_to_io([self, sql, timeout]() mutable {
      return self->run_query_awaitable(std::move(sql), timeout);
    });
  }

  MY_MYSQL_LEGACY_QUERY_DEPRECATED
  IO<MysqlSessionState> run_query(
      std::function<MyResult<std::string>(mysql::pooled_connection&)>
          sql_generator,
      std::chrono::seconds timeout = std::chrono::seconds(5)) {
    auto self = shared_from_this();
    return query_awaitable_to_io(
        [self, sql_generator = std::move(sql_generator), timeout]() mutable {
          return self->run_query_awaitable(std::move(sql_generator), timeout);
        });
  }

 private:
  template <typename AwaitableFactory>
  IO<MysqlSessionState> query_awaitable_to_io(AwaitableFactory factory) {
    return IO<MysqlSessionState>(
        [executor = executor_, factory = std::move(factory)](
            typename IO<MysqlSessionState>::Callback callback) mutable {
          asio::co_spawn(
              executor,
              complete_legacy_query(std::move(factory), std::move(callback)),
              asio::detached);
        });
  }

  template <typename AwaitableFactory>
  static asio::awaitable<void> complete_legacy_query(
      AwaitableFactory factory,
      typename IO<MysqlSessionState>::Callback callback) {
    try {
      callback(co_await factory());
    } catch (const std::exception& ex) {
      callback(QueryResult::Err(Error{1, ex.what()}));
    } catch (...) {
      callback(QueryResult::Err(Error{1, "Unknown coroutine failure"}));
    }
  }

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
};

}  // namespace monad

#undef MY_MYSQL_LEGACY_QUERY_DEPRECATED
