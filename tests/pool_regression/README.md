# Connection-pool regression tests

These tests use a disposable MySQL database, not the application's database or reset scripts. They cover configuration round-trip/ping interval, retained results with a one-connection pool, SQL errors, generator errors/exceptions, cancelled acquisition timeouts, and legacy callback compatibility.

Start a temporary server bound to loopback:

```sh
docker run -d --rm --name mysql-pool-regression \
  -e MYSQL_ROOT_PASSWORD=pool-regression-only \
  -e MYSQL_DATABASE=pool_regression \
  -p 127.0.0.1::3306 mysql:8.0 --max-connections=20
docker port mysql-pool-regression 3306
```

Wait for MySQL to be ready. Configure with a prefix providing Boost (including MySQL), OpenSSL and GoogleTest; set the printed port when running tests:

```sh
cmake -S tests/pool_regression -B build-pool-regression \
  -DCMAKE_PREFIX_PATH=/path/to/vcpkg_installed/x64-linux-cpp20
cmake --build build-pool-regression -j2
MYSQL_POOL_TEST_PORT=PORT ctest --test-dir build-pool-regression --output-on-failure
docker stop mysql-pool-regression
```

The fixed password is exclusively for this throwaway test instance. No existing database contents are required or modified. Missing MYSQL_POOL_TEST_PORT fails integration tests rather than silently connecting to a default database.

Query result states no longer carry a checked-out connection: the result data remains owned and readable after the connection is returned. Multi-statement transactions should execute in one SQL operation or use a dedicated connection API, not rely on a result state's connection.
