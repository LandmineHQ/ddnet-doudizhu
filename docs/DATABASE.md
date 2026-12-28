## Importing the official DDNet Database

```sh
$ wget https://ddnet.org/stats/ddnet-sql.zip # (~2.5 GiB)
$ unzip ddnet-sql.zip
$ yay -S mariadb mysql-connector-c++
$ sudo mysql_install_db --user=mysql --basedir=/usr --datadir=/var/lib/mysql
$ sudo systemctl start mariadb
$ sudo mysqladmin -u root password 'PW'
$ mysql -u root -p'PW'
MariaDB [(none)]> create database teeworlds; create user 'teeworlds'@'localhost' identified by 'PW2'; grant all privileges on teeworlds.* to 'teeworlds'@'localhost'; flush privileges;
# this takes a while, you can remove the KEYs in record_race.sql to trade performance in queries
$ mysql -u teeworlds -p'PW2' teeworlds < ddnet-sql/record_*.sql

$ cat mine.cfg
sv_use_sql 1
add_sqlserver r teeworlds record teeworlds "PW2" "localhost" "3306"
add_sqlserver w teeworlds record teeworlds "PW2" "localhost" "3306"

$ cmake -Bbuild -DMYSQL=ON -GNinja
$ cmake --build build --target DDNet-Server
$ build/DDNet-Server -f mine.cfg
```

## Dou Dizhu bean points

The Dou Dizhu game type keeps its own tables. It never reads or writes the race
points in `record_points` / `%s_points`, so a modded server can share a database
with the racing statistics without either side changing the other's numbers.
All three table names carry the configured SQL prefix `%s`.

In the default Docker deployment the SQLite file is stored in the named volume
at `/opt/ddnet/data/ddnet-server.sqlite`: the container entrypoint links
`/home/ddnet/.local/share/ddnet` to the volume, so the default
`sv_sqlite_file ddnet-server.sqlite` resolves into the volume without changing
the configuration. On the first start after upgrading, an older database under
`/home/ddnet/.local/share/ddnet` (with its `-wal` and `-shm` sidecars) is moved
into the volume; an existing database in the volume is never overwritten and
the older copy is kept as `ddnet-server.sqlite.legacy`.

```sql
-- SQLite: the collate is BINARY. MySQL uses utf8mb4_bin instead.
CREATE TABLE IF NOT EXISTS %s_ddz_points (
    Name   VARCHAR(15) COLLATE BINARY NOT NULL,
    Points BIGINT NOT NULL DEFAULT 0,
    PRIMARY KEY (Name)
);

CREATE TABLE IF NOT EXISTS %s_ddz_hands (
    HandId VARCHAR(64) COLLATE BINARY NOT NULL,
    Name   VARCHAR(15) COLLATE BINARY NOT NULL,
    Delta  BIGINT NOT NULL,
    PRIMARY KEY (HandId, Name)
);

-- Same columns as %s_ddz_hands.
CREATE TABLE IF NOT EXISTS %s_ddz_hands_backup (
    HandId VARCHAR(64) COLLATE BINARY NOT NULL,
    Name   VARCHAR(15) COLLATE BINARY NOT NULL,
    Delta  BIGINT NOT NULL,
    PRIMARY KEY (HandId, Name)
);
```

`Name` is the exact name bytes the server reported, so the comparison is
case-sensitive and does not merge `Alice` with `alice`. Inheritance of a total
by name is not authentication: two clients using the same name share one total.

`(HandId, Name)` is the idempotency key. A settled hand is submitted as one
transaction that inserts its ledger rows and adds each delta to the totals. A
row that already exists with the same delta is a replay and does not add again;
a row that exists with a different delta is a conflict and the whole hand rolls
back. Totals saturate at the `BIGINT` range instead of wrapping.

In-hand item purchases can reuse the same tables and transaction path in `CPoints` (`item-<nonce>-<client>-<sequence>` ledger id with a negative delta), which is exercised by the unit tests. In the current game mode, throwing eggs and tomatoes is free (`EGG_PRICE = TOMATO_PRICE = 0`) and does not write to the points ledger. A replay of
the same paid key never deducts again. No balance floor is enforced, so the stored
total may become negative. The controller only emits the throw animation,
broadcast and balance whisper after the normal transaction commits and reads
the authoritative total back from the database; backup-only or failed writes
never count as a purchase.

Writes go through the connection pool's four phases: `BACKUP_FIRST` stores the
intent in `%s_ddz_hands_backup`, `NORMAL` applies the transaction to the main
database, and `NORMAL_SUCCEEDED` deletes the intent copy. When the normal phase
fails, `NORMAL_FAILED` keeps the backup row: it is the only record of that hand
and is deliberately not replayed back into the main tables, because a retry
after a lost commit response could otherwise credit the hand twice. Resolving
such a row is a manual step.

The client scoreboard is an integer field with a limited range. Values outside
`[-999, 99999]` are clamped for display only; `/points [player_name]` reports
the exact stored beans and `/rank [player_name]` reports the rank, where players
with equal totals share a rank.
