# NexoraDB

Current version: **0.5.3**. [Release notes](https://github.com/BlackProgrammer-prog/NexoraDB/blob/main/docs/releases/v0.5.3.md).

NexoraDB is a hybrid document and graph database engine with a Python API,
FastAPI administration service, NexoraQL parser, CLI, and bundled web dashboard.

For installation, usage, architecture, and development documentation, see the
[project repository](https://github.com/BlackProgrammer-prog/NexoraDB).

NexoraDB is licensed under the Apache License 2.0.

## Native IAM in 0.5.3

Before starting the server, enroll a fresh empty store with
`nexoradb-iam init /absolute/path/to/db`, or stop the old service, back up and
explicitly migrate an existing store with `nexoradb-iam adopt /absolute/path/to/db`.
Set `NEXORADB_DB_PATH` to that absolute path. Save the one-time owner recovery
factors offline. Owner registration is local; the React Register page cannot
create the initial account. Only the initial protected owner can grant SuperUser.

React `/security` and TUI **Account and access** provide user/password/permission
forms. Non-owner password resets use an administrator-issued one-time token;
owner recovery uses `nexoradb-iam recover /absolute/path/to/db` with the service
stopped. Read the [IAM guide](https://github.com/BlackProgrammer-prog/NexoraDB/blob/main/docs/security/native-iam.md)
before migration. Enrolled stores cannot be downgraded in place.

## Platform support

The binary wheels bundle the native C++ database engine and currently
support **Ubuntu Linux on x86_64 with CPython 3.10 only**. Windows, macOS,
other Linux distributions, ARM processors, PyPy, and other Python versions
are not supported by this release. WSL is supported through its Ubuntu Linux environment,
not as a native Windows wheel.

## Version 0.3.0 upgrade notice

This release changes native interfaces and storage/recovery behavior. Back up
documents **and** graphs while the old deployment is stopped before opening the
only copy with a newer engine. Rebuild the native module; do not mix a 0.2.x
library with 0.3.0 Python files. Legacy raw graph files require explicit source
rebuild/conversion, and graph-only mutations are not reproduced by source rebuild.
Rollback uses a pre-upgrade backup in a new directory, not an in-place downgrade.
See the repository's `docs/releases/v0.3.0.md` and `docs/cpp/PRODUCTION_RECOVERY.md`.

## Install from PyPI

Create a virtual environment and install the package:

```bash
python3.10 -m venv .venv
source .venv/bin/activate
python -m pip install --upgrade pip
pip install NexoraDataBase
```

The package name on PyPI is `NexoraDataBase`; the name used in Python code is
`nexoradb`. Confirm that the native engine loads correctly:

```bash
python -c "import nexoradb; print(nexoradb.__version__)"
```

## Basic usage

Start the server after the initialization described above:

```bash
export NEXORADB_DB_PATH=/absolute/path/to/db
nexoradb server --host 127.0.0.1 --port 8000
```

In your Python application, connect with the account created during initialization:

```python
from getpass import getpass
from nexoradb.api import NexoraDBClient

with NexoraDBClient.connect(
    url="http://127.0.0.1:8000",
    username=input("Username: "),
    password=getpass("Password: "),
) as db:
    db.create_collection("users")
    db.insert_one("users", {"_id": "u1", "name": "Alice", "age": 28})
    print(db.find("users", limit=10).rows)

    result = db.execute(
        "SELECT name, age FROM users WHERE age >= $age LIMIT $limit;",
        {"age": 18, "limit": 10},
    )
    print(result.rows)
```

Run the collection creation and insert once on a fresh database. Documents are
Python dictionaries; query values use bound parameters. The driver manages
authentication and connection pooling, and closes connections on context exit.
Remote servers require HTTPS. Applications can also use
`connect(url=..., token=...)` from `nexoradb.api` with an application token.
See the [driver guide](https://github.com/BlackProgrammer-prog/NexoraDB/blob/main/NexoraDB/src/nexoradb/api/README.md)
for batches, cursors, and errors.

Upgrade to the latest published version with:

```bash
pip install --upgrade NexoraDataBase
```
