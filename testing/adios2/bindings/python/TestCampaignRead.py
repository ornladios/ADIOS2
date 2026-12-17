#!/usr/bin/env python
# SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
# SPDX-License-Identifier: Apache-2.0
"""Reader compatibility with ACA 0.7 and the additive ACA 0.8 schema."""

import socket
import sqlite3
import tempfile
import unittest
from contextlib import closing
from pathlib import Path

import adios2
import numpy as np


SCHEMA = """
CREATE TABLE info(id TEXT, name TEXT, version TEXT, modtime INT);
CREATE TABLE key(keyid TEXT PRIMARY KEY);
CREATE TABLE host(hostname TEXT PRIMARY KEY, longhostname TEXT, modtime INT,
                  deltime INT, default_protocol TEXT);
CREATE TABLE directory(hostid INT, name TEXT, modtime INT, deltime INT,
                       PRIMARY KEY(hostid,name));
CREATE TABLE timeseries(tsid INTEGER PRIMARY KEY, name TEXT UNIQUE);
CREATE TABLE dataset(name TEXT PRIMARY KEY, uuid TEXT, modtime INT, deltime INT,
                     fileformat TEXT, tsid INT, tsorder INT);
CREATE TABLE replica(datasetid INT, hostid INT, dirid INT, archiveid INT, name TEXT,
                     modtime INT, deltime INT, keyid INT, size INT);
CREATE TABLE file(fileid INTEGER PRIMARY KEY, name TEXT, compression INT,
                  lenorig INT, lencompressed INT, modtime INT, checksum TEXT, data BLOB);
CREATE TABLE repfiles(replicaid INT, fileid INT, PRIMARY KEY(replicaid,fileid));
CREATE TABLE accuracy(replicaid INT PRIMARY KEY, accuracy REAL, norm REAL, relative INT);
CREATE TABLE resolution(replicaid INT PRIMARY KEY, x INT, y INT);
CREATE TABLE archive(dirid INT, tarname TEXT, system TEXT, notes BLOB);
CREATE TABLE archiveidx(archiveid INT, replicaid INT, filename TEXT,
                        offset INT, offset_data INT, size INT);
"""


class TestCampaignRead(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.values = np.arange(6, dtype=np.float64)
        with adios2.Stream(str(self.root / "data.bp"), "w") as writer:
            writer.write("values", self.values, [6], [0], [6])

    def campaign(self, version, sparse=False, deleted=False):
        path = self.root / "data.aca"
        host, directory, key = (17, 29, 9) if sparse else (1, 1, 1)
        with closing(sqlite3.connect(path)) as database, database:
            database.executescript(SCHEMA)
            database.execute("INSERT INTO info VALUES ('ACA','Campaign',?,0)", (version,))
            database.execute("INSERT INTO key(rowid,keyid) VALUES (?,'unused-local-key')", (key,))
            database.execute(
                "INSERT INTO host(rowid,hostname,longhostname,default_protocol) VALUES (?,?,?,'')",
                (host, socket.gethostname(), socket.getfqdn()),
            )
            database.execute(
                "INSERT INTO directory(rowid,hostid,name) VALUES (?,?,?)",
                (directory, host, str(self.root)),
            )
            database.execute(
                "INSERT INTO dataset(rowid,name,uuid,modtime,deltime,fileformat,tsid,tsorder) "
                "VALUES (13,'data.bp','dataset-uuid',0,0,'ADIOS',0,0)"
            )
            database.execute(
                "INSERT INTO replica VALUES (13,?,?,0,'data.bp',0,0,?,0)", (host, directory, key)
            )
            if deleted:
                database.execute(
                    "INSERT INTO dataset(rowid,name,uuid,modtime,deltime,fileformat,tsid,tsorder) "
                    "VALUES (31,'gone.bp','gone-uuid',0,1,'ADIOS',0,0)"
                )
                database.execute(
                    "INSERT INTO replica VALUES (31,?,?,0,'gone.bp',0,0,0,0)", (host, directory)
                )
            if version == "0.8":
                # Additive merge tables are intentionally outside the reader's queries.
                database.execute(
                    "CREATE TABLE entity_identity(kind TEXT, local_id INT, uuid TEXT, active INT)"
                )
                database.execute("CREATE TABLE change_log(uuid TEXT PRIMARY KEY, after_value TEXT)")
                database.execute("INSERT INTO change_log VALUES ('ignored','not application data')")
        return path

    def check_read(self, version, sparse=False, deleted=False):
        path = self.campaign(version, sparse, deleted)
        before = path.read_bytes()
        adios = adios2.Adios()
        io = adios.declare_io("campaign-test")
        io.set_parameter("hostname", socket.gethostname())
        with adios2.FileReader(io, str(path)) as reader:
            self.assertIn("data.bp/values", reader.available_variables())
            self.assertNotIn("gone.bp/values", reader.available_variables())
            np.testing.assert_array_equal(reader.read("data.bp/values"), self.values)
        self.assertEqual(path.read_bytes(), before)

    def test_deferred_byte_selections(self):
        payload = b"0123456789abcdef"
        for embedded in (False, True):
            for image in (False, True):
                path = self.root / "bytes.aca"
                path.unlink(missing_ok=True)
                name = "image.png" if image else "text.txt"
                (self.root / name).write_bytes(payload)
                with closing(sqlite3.connect(path)) as db, db:
                    db.executescript(SCHEMA)
                    db.execute("INSERT INTO info VALUES ('ACA','bytes','0.8',0)")
                    db.execute(
                        "INSERT INTO host VALUES (?,?,0,0,?)",
                        (
                            "fixture-remote" if embedded else socket.gethostname(),
                            "127.0.0.1:1",
                            "https" if embedded else "",
                        ),
                    )
                    db.execute("INSERT INTO directory VALUES (1,?,0,0)", (str(self.root),))
                    db.execute("INSERT INTO archive VALUES (1,'','https',NULL)")
                    db.execute(
                        "INSERT INTO dataset VALUES (?, 'bytes-uuid',0,0,?,0,0)",
                        (name, "IMAGE" if image else "TEXT"),
                    )
                    db.execute(
                        "INSERT INTO replica VALUES (1,1,1,0,?,0,0,0,?)", (name, len(payload))
                    )
                    if image:
                        db.execute("INSERT INTO resolution VALUES (1,2,2)")
                    if embedded:
                        db.execute(
                            "INSERT INTO file VALUES (1,?,0,?,?,0,'',?)",
                            (name, len(payload), len(payload), payload),
                        )
                        db.execute("INSERT INTO repfiles VALUES (1,1)")
                for threads in ("1", "4", "0"):
                    with self.subTest(embedded=embedded, image=image, threads=threads):
                        adios = adios2.Adios()
                        io = adios.declare_io("bytes")
                        io.set_parameters(
                            {
                                "Threads": threads,
                                "CachePath": str(self.root / "cache"),
                                "Hostname": socket.gethostname(),
                            }
                        )
                        engine = io.open(str(path), adios2.Mode.ReadRandomAccess)
                        var = io.inquire_variable(name + ("/2x2" if image else ""))
                        self.assertIsNotNone(var)
                        dtype = np.uint8 if image else np.int8
                        a, b = np.zeros(4, dtype), np.zeros(5, dtype)
                        var.set_selection([[2], [4]])
                        engine.get(var, a, adios2.Mode.Deferred)
                        var.set_selection([[9], [5]])
                        engine.get(var, b, adios2.Mode.Deferred)
                        self.assertFalse(a.any())
                        engine.perform_gets()
                        self.assertEqual(a.tobytes(), payload[2:6])
                        self.assertEqual(b.tobytes(), payload[9:14])
                        engine.perform_gets()
                        a.fill(0)
                        var.set_selection([[2], [4]])
                        engine.get(var, a, adios2.Mode.Deferred)
                        engine.close()
                        self.assertEqual(a.tobytes(), payload[2:6])

    def test_07(self):
        self.check_read("0.7")

    def test_08(self):
        self.check_read("0.8")

    def test_sparse_07(self):
        self.check_read("0.7", sparse=True)

    def test_sparse_08(self):
        self.check_read("0.8", sparse=True)

    def test_deleted_adios_dataset(self):
        self.check_read("0.8", sparse=True, deleted=True)

    def test_unsupported_version(self):
        path = self.campaign("0.9")
        with self.assertRaisesRegex(ValueError, "reads ACA versions 0.7 and 0.8"):
            adios2.FileReader(str(path))


if __name__ == "__main__":
    unittest.main()
