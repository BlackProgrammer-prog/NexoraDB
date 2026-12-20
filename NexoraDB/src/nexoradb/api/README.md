# NexoraDB External API and Python Driver

## Connect with a username and password

Install `NexoraDataBase` and start an initialized NexoraDB server as shown in
the [project quick start](../../../../README.md#quick-start).

```python
from getpass import getpass
from nexoradb.api import NexoraDBClient

with NexoraDBClient.connect(
    url="http://127.0.0.1:8000",
    username=input("Username: "),
    password=getpass("Password: "),
) as db:
    result = db.execute("SHOW COLLECTIONS;")
    print(result.rows)
```

The context manager logs out the session it created and closes the connection
pool. Use HTTPS for remote servers; plain HTTP is allowed only on loopback.
The driver connects to the server; applications do not need to construct a
`DocEngine` or parser executor.

## Write durability

Document writes now default to **Durable** in native and service startup. Select
`NEXORADB_ROCKS_DURABILITY=durable|buffered` explicitly for the server; hardware tuning cannot override it.
Inspect `SYSTEM INFO;`, `SHOW PERFORMANCE;` or native `durability_report()` for effective flags.
Buffered keeps WAL enabled but does not promise machine/power-loss durability. Transaction staging is not commit;
HTTP 200 alone is not a successful write ACK when `statementErrors` is nonempty. IO/commit failure or a lost
write response can have an unknown outcome. See `docs/cpp/DOCUMENT_DURABILITY_CONTRACT_FA.md` in the source tree
for migration, graph scope, crash evidence and retry limitations.

## Server resource policy

Admin/API startup now defaults to `NEXORADB_ROCKS_AUTO_TUNE=true`: it bounds RocksDB workers using
visible CPU affinity/cgroup v2 quotas and conservatively caps the configured cache+memtable budget.
It never increases `NEXORADB_ROCKS_MEMORY_MB`; disable this startup policy with
`NEXORADB_ROCKS_AUTO_TUNE=false` for fixed-budget experiments. This is not a whole-process RSS limit
and does not change durability. See `docs/cpp/HARDWARE_AWARE_TUNING_FA.md` in the source repository
for scope, read-only inspection and unsupported environments.

## Issue an application token

Create a token from the admin API with an admin bearer token:

```bash
curl -X POST http://localhost:8000/apps/tokens \
  -H "Authorization: Bearer <admin-token>" \
  -H "Content-Type: application/json" \
  -d '{"appId":"billing-service","appName":"Billing Service","scopes":["query:execute"]}'
```

## Use the Python driver

```python
from nexoradb.api import connect

with connect(url="http://localhost:8000", token="<app-token>") as db:
    result = db.execute("SHOW COLLECTIONS;")
    print(result.rows)
    print(result.execution_time_ms)
```

Query execution uses `/api/v1/query` by default. Connections authenticate with
either a native login session or an application token; token permissions must
allow the operations being executed.
The admin monitoring dashboard reports these clients as `api-driver` connections.

## Documents and queries

Inside a connected client's `with` block, use document helpers or NexoraQL:

```python
db.create_collection("users")
db.insert_one("users", {"_id": "u1", "name": "Alice", "age": 28})
db.insert_many("users", [
    {"_id": "u2", "name": "Bob", "age": 31},
    {"_id": "u3", "name": "Charlie", "age": 17},
])
print(db.find("users", limit=10).rows)

result = db.execute(
    "SELECT name, age FROM users WHERE age >= $age LIMIT $limit;",
    {"age": 18, "limit": 10},
)
print(result.rows)

db.execute("UPDATE users SET age = $age WHERE _id = $id;", {"age": 29, "id": "u1"})
db.execute("DELETE FROM users WHERE _id = $id;", {"id": "u3"})
```

Run these writes once on a fresh collection. `insert_many` accepts 1–1000
documents per call, subject to the 2 MiB request limit. Parameters bind values;
they cannot replace collection or field names. Graph queries also use `execute()`.
Results expose `rows`, `columns`, `raw`, and `execution_time_ms`.

## Stream results

```python
with db.cursor("SELECT * FROM users LIMIT $limit;", {"limit": 1000}, batch_size=128) as rows:
    for document in rows:
        print(document)
```

Keep the client open while consuming the cursor. Its context manager releases
the response even when iteration ends early.

## Handle errors

`NexoraDBAuthError` reports authentication or permission failures;
`NexoraDBPoolBusy` means no connection was acquired and the request was not sent.
Other query failures raise `NexoraDBError`. Import these from `nexoradb.api`.

`NexoraDBOutcomeUnknown` means a request may have committed before the response
was lost. Reconcile the write before retrying. For writes submitted through
`execute()` or `insert_many()`, pass a stable `idempotency_key` and use
`db.query_request_status(key)` to inspect its status; retries must use the same
key and request. The driver does not automatically retry writes.
