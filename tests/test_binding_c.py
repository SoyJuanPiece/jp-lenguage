import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from jp.runtime_c import JPVM

LIB = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "libjp.so")


@unittest.skipUnless(os.path.exists(LIB), "libjp.so no disponible")
class TestBindingC(unittest.TestCase):
    def test_eval_entero(self):
        with JPVM() as vm:
            self.assertEqual(vm.evaluar("20 + 22"), 42)

    def test_eval_texto(self):
        with JPVM() as vm:
            self.assertEqual(vm.evaluar('"hola".mayusculas()'), "HOLA")

    def test_version(self):
        from jp.runtime_c import version_api, version_runtime
        self.assertEqual(version_api(), 1)
        self.assertTrue(version_runtime().startswith("1."))


if __name__ == "__main__":
    unittest.main()