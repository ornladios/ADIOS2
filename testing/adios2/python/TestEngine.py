# SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
#
# SPDX-License-Identifier: Apache-2.0

from adios2.adios import Adios

import adios2.bindings as bindings

import unittest
import numpy as np


class TestEngine(unittest.TestCase):
    def test_close(self):
        adios = Adios()
        io = adios.declare_io("BPWriter")
        with io.open("pythontestengine.bp", bindings.Mode.Write):
            pass

    def test_put(self):
        adios = Adios()
        with adios.declare_io("BPWriter") as io:
            pressure = io.define_variable("pressure")
            temps = io.define_variable("temps", np.empty([1], dtype=np.int64))
            with io.open("pythontestengine.bp", bindings.Mode.Write) as engine:
                engine.put(pressure, "35PSI")
                temps_measures = np.array([35, 40, 30, 45], dtype=np.int64)
                engine.put(temps, temps_measures)

    def test_get(self):
        adios = Adios()
        with adios.declare_io("BPWriter") as io:
            pressure = io.define_variable("pressure")
            temps = io.define_variable(
                name="temps",
                content=np.empty([1], dtype=np.int64),
                start=[0],
                shape=[4],
                count=[4],
            )
            with io.open("pythontestengine.bp", bindings.Mode.Write) as engine:
                engine.put(pressure, "35PSI")
                temps_measures = np.array([35, 40, 30, 45], dtype=np.int64)
                engine.put(temps, temps_measures)

        with adios.declare_io("BPReader") as reader:
            with reader.open("pythontestengine.bp", bindings.Mode.Read) as engine:
                engine.begin_step()
                pressure = reader.inquire_variable("pressure")
                temps = reader.inquire_variable("temps")
                pressure_reading = engine.get(pressure)
                temps_reading = np.empty([4], dtype=np.int64)
                engine.get(temps, temps_reading)
                info = engine.blocks_info("temps", 0)
                engine.end_step()
                self.assertEqual(pressure_reading, "35PSI")
                self.assertTrue(np.array_equal(temps_reading, np.array([35, 40, 30, 45])))

                self.assertIsNot(info, None)
                self.assertEqual(info[0]["Start"], "0")
                self.assertEqual(info[0]["Count"], "4")
                self.assertEqual(info[0]["WriterID"], "0")

    def test_non_contiguous(self):
        a = np.arange(20, dtype=np.float64).reshape(4, 5)
        adios = Adios()
        with adios.declare_io("BPWriter") as io:
            var = io.define_variable("a", a, [4, 3], [0, 0], [4, 3])
            rows = io.define_variable("rows", a, [2, 5], [0, 0], [2, 5])
            with io.open("pythontestnoncontig.bp", bindings.Mode.Write) as engine:
                with self.assertRaises(ValueError):
                    engine.put(var, a[:, ::2])
                with self.assertRaises(ValueError):
                    engine.put(var, np.asfortranarray(a[:, :3]))
                with self.assertRaises(ValueError):
                    io.define_attribute("attr", a[:, ::2])
                engine.put(var, np.ascontiguousarray(a[:, ::2]))
                engine.put(rows, a[1:3], bindings.Mode.Sync)

        with adios.declare_io("BPReader") as reader:
            with reader.open("pythontestnoncontig.bp", bindings.Mode.Read) as engine:
                engine.begin_step()
                var = reader.inquire_variable("a")
                rows = reader.inquire_variable("rows")
                out = np.zeros((4, 6), dtype=np.float64)
                with self.assertRaises(ValueError):
                    engine.get(var, out[:, ::2])
                got = np.empty((4, 3), dtype=np.float64)
                engine.get(var, got)
                got_rows = np.empty((2, 5), dtype=np.float64)
                engine.get(rows, got_rows)
                engine.end_step()
                self.assertTrue(np.array_equal(got, a[:, ::2]))
                self.assertTrue(np.array_equal(got_rows, a[1:3]))

    def test_steps(self):
        adios = Adios()
        with adios.declare_io("BPWriter") as io:
            pressure = io.define_variable("pressure")
            with io.open("pythontestengine.bp", bindings.Mode.Write) as engine:
                for step in range(0, 10):
                    engine.begin_step()
                    self.assertTrue(engine.between_step_pairs())
                    engine.put(pressure, f"{step}PSI")
                    engine.end_step()
                    self.assertFalse(engine.between_step_pairs())

        with adios.declare_io("BPReader") as reader:
            with reader.open("pythontestengine.bp", bindings.Mode.Read) as engine:
                for i in range(0, engine.steps()):
                    engine.begin_step()
                    pressure = reader.inquire_variable("pressure")
                    pressure_reading = engine.get(pressure)
                    self.assertEqual(pressure_reading, f"{i}PSI")
                    engine.end_step()

    def test_blockinfo(self):
        adios = Adios()
        with adios.declare_io("BPWriter") as io:
            temps = io.define_variable("temps", np.empty([4], dtype=np.int64))
            with io.open("pythontestengine.bp", bindings.Mode.Write) as engine:
                temps_measures = np.array([35, 40, 30, 45], dtype=np.int64)
                engine.put(temps, temps_measures)

        with adios.declare_io("BPReader") as reader:
            with reader.open("pythontestengine.bp", bindings.Mode.Read) as engine:
                engine.begin_step()
                all_blocks = engine.all_blocks_info("temps")
                temps = reader.inquire_variable("temps")
                info = engine.blocks_info("temps", 0)
                engine.end_step()

                self.assertIsNot(info, None)
                self.assertEqual(info[0]["Start"], "0")
                self.assertEqual(info[0]["Count"], "0")
                self.assertEqual(info[0]["WriterID"], "0")
                self.assertEqual(info, all_blocks[0])

    def test_blockinfo_minmax_8bit(self):
        # BP5 answers from MinBlocksInfo, BP4 from the typed BlocksInfo
        for engine_type in ("BP5", "BP4"):
            with self.subTest(engine=engine_type):
                fname = f"pythontestengine8bit{engine_type}.bp"
                adios = Adios()
                with adios.declare_io("BPWriter") as io:
                    io.set_engine(engine_type)
                    u8 = io.define_variable("u8", np.empty([3], dtype=np.uint8), [3], [0], [3])
                    i8 = io.define_variable("i8", np.empty([3], dtype=np.int8), [3], [0], [3])
                    u8_data = np.array([65, 200, 255], dtype=np.uint8)
                    i8_data = np.array([-100, 5, 120], dtype=np.int8)
                    with io.open(fname, bindings.Mode.Write) as engine:
                        engine.put(u8, u8_data)
                        engine.put(i8, i8_data)

                with adios.declare_io("BPReader") as reader:
                    reader.set_engine(engine_type)
                    with reader.open(fname, bindings.Mode.Read) as engine:
                        engine.begin_step()
                        u8_info = engine.blocks_info("u8", 0)
                        i8_info = engine.blocks_info("i8", 0)
                        engine.end_step()

                        self.assertEqual(u8_info[0]["Min"], "65")
                        self.assertEqual(u8_info[0]["Max"], "255")
                        self.assertEqual(i8_info[0]["Min"], "-100")
                        self.assertEqual(i8_info[0]["Max"], "120")

                with adios.declare_io("BPReaderRRA") as reader:
                    reader.set_engine(engine_type)
                    with reader.open(fname, bindings.Mode.ReadRandomAccess) as engine:
                        i8_all = engine.all_blocks_info("i8")
                        self.assertEqual(len(i8_all), 1)
                        self.assertEqual(i8_all[0][0]["Min"], "-100")


if __name__ == "__main__":
    unittest.main()
