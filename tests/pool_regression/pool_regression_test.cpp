#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <future>

#include "mysql_monad.hpp"

using namespace std::chrono_literals;

struct TestConfig : sql::IMysqlConfigProvider {
  sql::MysqlConfig config{};
  TestConfig() {
    config.host = "127.0.0.1";
    config.port = std::getenv("MYSQL_POOL_TEST_PORT")
                      ? std::stoi(std::getenv("MYSQL_POOL_TEST_PORT"))
                      : 0;
    config.username = "root";
    config.password = "pool-regression-only";
    config.database = "pool_regression";
    config.thread_safe = true;
    config.max_size = 1;
  }
  const sql::MysqlConfig& get() const override { return config; }
};

TEST(PoolConfig, CapacityAndPingSurviveRoundTrip) {
  TestConfig provider;
  EXPECT_EQ(sql::MysqlConfig{}.max_size, 32u);
  provider.config.max_size = 7;
  provider.config.ping_interval = 123;
  auto decoded =
      json::value_to<sql::MysqlConfig>(json::value_from(provider.config));
  auto params = sql::params(decoded);
  EXPECT_EQ(params.initial_size, 1u);
  EXPECT_EQ(params.max_size, 7u);
  EXPECT_EQ(params.ping_interval, 123s);
  decoded.ping_interval = 0;
  EXPECT_EQ(sql::params(decoded).ping_interval, 0s);
}

class PoolRegression : public testing::Test {
 protected:
  TestConfig config;
  cjj365::MysqlIoContextManager manager;
  customio::ConsoleOutputWithColor output;
  std::unique_ptr<sql::MysqlPoolWrapper> pool;
  std::shared_ptr<monad::MonadicMysqlSession> session;

  void SetUp() override {
    ASSERT_NE(config.config.port, 0)
        << "Set MYSQL_POOL_TEST_PORT to a disposable test MySQL instance";
    pool = std::make_unique<sql::MysqlPoolWrapper>(manager, config);
    session = std::make_shared<monad::MonadicMysqlSession>(*pool, output);
  }
  void TearDown() override {
    session.reset();
    if (pool) pool->stop();
    manager.stop();
    pool.reset();
  }
  using QueryResult = monad::MonadicMysqlSession::QueryResult;
  static asio::awaitable<void> finish(
      monad::MonadicMysqlSession::QueryAwaitable op,
      std::shared_ptr<std::promise<QueryResult>> promise) {
    try {
      promise->set_value(co_await std::move(op));
    } catch (...) {
      promise->set_exception(std::current_exception());
    }
  }
  std::future<QueryResult> launch(
      monad::MonadicMysqlSession::QueryAwaitable op) {
    auto promise = std::make_shared<std::promise<QueryResult>>();
    auto future = promise->get_future();
    asio::co_spawn(manager.ioc(), finish(std::move(op), promise),
                   asio::detached);
    return future;
  }
  QueryResult query(std::string sql) {
    auto f = launch(session->run_query_awaitable(std::move(sql)));
    if (f.wait_for(8s) != std::future_status::ready)
      throw std::runtime_error("query did not complete");
    return f.get();
  }
};

TEST_F(PoolRegression, RetainedResultsDoNotExhaustSingleConnectionPool) {
  auto first = query("SELECT 41");
  ASSERT_TRUE(first.is_ok());
  ASSERT_FALSE(first.value().has_error());
  EXPECT_FALSE(first.value().conn.valid());
  EXPECT_EQ(pool->active(), 0);
  auto second = query("SELECT 42");
  ASSERT_TRUE(second.is_ok());
  ASSERT_FALSE(second.value().has_error());
  EXPECT_EQ(first.value().results.rows()[0][0].as_int64(), 41);
  EXPECT_EQ(second.value().results.rows()[0][0].as_int64(), 42);
}

TEST_F(PoolRegression, SqlErrorReturnsConnection) {
  auto failed = query("SELECT missing_column FROM missing_table");
  ASSERT_TRUE(failed.is_ok());
  ASSERT_TRUE(failed.value().has_error());
  EXPECT_FALSE(failed.value().conn.valid());
  EXPECT_EQ(pool->active(), 0);
  auto recovered = query("SELECT 1");
  ASSERT_TRUE(recovered.is_ok());
  EXPECT_FALSE(recovered.value().has_error());
}

TEST_F(PoolRegression, GeneratorErrorAndExceptionReturnConnection) {
  auto failed =
      launch(session->run_query_awaitable([](mysql::pooled_connection&) {
        return monad::MyResult<std::string>::Err(
            monad::Error{1, "test rejection"});
      })).get();
  EXPECT_TRUE(failed.is_err());
  EXPECT_EQ(pool->active(), 0);
  auto throwing = launch(session->run_query_awaitable(
      [](mysql::pooled_connection&) -> monad::MyResult<std::string> {
        throw std::runtime_error("test exception");
      }));
  EXPECT_THROW((void)throwing.get(), std::runtime_error);
  EXPECT_EQ(pool->active(), 0);
  auto recovered = query("SELECT 1");
  ASSERT_TRUE(recovered.is_ok());
  EXPECT_FALSE(recovered.value().has_error());
}

TEST_F(PoolRegression, TimeoutReleasesSessionBeforeOccupiedConnectionReturns) {
  auto held = pool->get().async_get_connection(asio::use_future).get();
  for (int i = 0; i < 3; ++i) {
    auto pending_session =
        std::make_shared<monad::MonadicMysqlSession>(*pool, output);
    std::weak_ptr<monad::MonadicMysqlSession> weak = pending_session;
    auto promise = std::make_shared<
        std::promise<monad::MonadicMysqlSession::QueryResult>>();
    auto future = promise->get_future();
    {
      auto op = pending_session->run_query("SELECT 1", 1s);
      op.run([promise](auto result) { promise->set_value(std::move(result)); });
    }
    pending_session.reset();
    ASSERT_EQ(future.wait_for(4s), std::future_status::ready);
    auto result = future.get();
    ASSERT_TRUE(result.is_ok());
    EXPECT_EQ(result.value().error, asio::error::timed_out);
    // Barrier runs after the completion coroutine destroys its captured
    // session.
    asio::post(manager.ioc(), asio::use_future).get();
    EXPECT_TRUE(weak.expired());
    EXPECT_EQ(pool->active(), 0);
  }
  held = {};
  auto recovered = query("SELECT 1");
  ASSERT_TRUE(recovered.is_ok());
  EXPECT_FALSE(recovered.value().has_error());
}

TEST_F(PoolRegression,
       LegacyCallbackOnceAndRetainedResultDoesNotHoldConnection) {
  auto promise =
      std::make_shared<std::promise<monad::MonadicMysqlSession::QueryResult>>();
  auto future = promise->get_future();
  std::atomic<int> calls{0};
  session->run_query("SELECT 7").run([promise, &calls](auto result) {
    ++calls;
    promise->set_value(std::move(result));
  });
  ASSERT_EQ(future.wait_for(8s), std::future_status::ready);
  auto result = future.get();
  ASSERT_TRUE(result.is_ok());
  EXPECT_FALSE(result.value().has_error());
  EXPECT_FALSE(result.value().conn.valid());
  auto recovered = query("SELECT 1");
  ASSERT_TRUE(recovered.is_ok());
  EXPECT_FALSE(recovered.value().has_error());
  EXPECT_EQ(calls, 1);
}
