"""F2 — Generadores: `generar f(...)` + `producir`, en los tres motores.

Cada programa se corre con el intérprete de árbol, la VM y el motor C (si
está compilado) y las salidas deben ser idénticas.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

RAIZ = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(RAIZ))

from jp.errores import ErrorJP  # noqa: E402
from jp.interprete import Interprete  # noqa: E402
from jp.lexer import tokenizar  # noqa: E402
from jp.parser import parsear  # noqa: E402
from jp.vm import MaquinaVM  # noqa: E402


def ejecutar_arbol(fuente: str) -> str:
    import io
    from contextlib import redirect_stdout

    buffer = io.StringIO()
    with redirect_stdout(buffer):
        Interprete().ejecutar(parsear(tokenizar(fuente)))
    return buffer.getvalue()


def ejecutar_vm(fuente: str) -> str:
    import io
    from contextlib import redirect_stdout

    buffer = io.StringIO()
    with redirect_stdout(buffer):
        MaquinaVM().ejecutar(parsear(tokenizar(fuente)))
    return buffer.getvalue()


def ejecutar_c(fuente: str) -> str:
    jpvm = RAIZ / "motor-c" / ("jpvm.exe" if os.name == "nt" else "jpvm")
    if not jpvm.is_file():
        raise unittest.SkipTest("falta el binario del motor: make -C motor-c")
    with tempfile.NamedTemporaryFile("w", suffix=".jp", delete=False, encoding="utf-8") as archivo:
        archivo.write(fuente)
        ruta = archivo.name
    try:
        proceso = subprocess.run(
            [str(jpvm), ruta], capture_output=True, text=True, encoding="utf-8"
        )
    finally:
        os.unlink(ruta)
    if proceso.returncode != 0:
        raise AssertionError(proceso.stderr.strip())
    return proceso.stdout


FUENTES = {
    "pares": """
funcion pares(n) {
  variable i = 0
  mientras i < n {
    producir i * 2
    i = i + 1
  }
}
variable g = generar pares(5)
para v en g { imprime(v) }
variable g2 = generar pares(3)
imprime(siguiente(g2))
imprime(siguiente(g2))
imprime(siguiente(g2))
imprime(siguiente(g2))
""",
    "llamadas_y_errores": """
funcion duplica(x) { retorna x * 2 }
funcion gen3() {
  intenta {
    producir duplica(10)
    producir 1/0
    producir "nunca"
  } atrapa e {
    producir "atrapado: " + e
  }
}
variable g = generar gen3()
imprime(siguiente(g))
imprime(siguiente(g))
imprime(siguiente(g))
imprime(siguiente(g))
variable suma = 0
para i, v en generar gen3() { suma = suma + 1 }
imprime(texto(suma))
""",
    "error_al_llamador": """
funcion mala() { producir 1; producir 5/0 }
variable g = generar mala()
imprime(siguiente(g))
intenta {
  imprime(siguiente(g))
} atrapa e {
  imprime("capturé: " + e)
}
imprime("sigo: " + texto(siguiente(g)))
""",
    "romper_a_mitad": """
funcion hasta(n) { variable i = 1; mientras i <= n { producir i; i = i + 1 } }
variable suma = 0
para v en generar hasta(100) {
  si v > 5 { romper }
  suma = suma + v
}
imprime(texto(suma))
""",
}


class TestGeneradores(unittest.TestCase):
    def _los_tres(self, nombre: str) -> None:
        fuente = FUENTES[nombre]
        arbol = ejecutar_arbol(fuente)
        vm = ejecutar_vm(fuente)
        self.assertEqual(arbol, vm, f"{nombre}: árbol y VM difieren")
        try:
            c = ejecutar_c(fuente)
        except unittest.SkipTest:
            return
        self.assertEqual(arbol, c, f"{nombre}: el motor C difiere")

    def test_pares(self) -> None:
        self._los_tres("pares")

    def test_llamadas_y_errores(self) -> None:
        self._los_tres("llamadas_y_errores")

    def test_error_al_llamador(self) -> None:
        self._los_tres("error_al_llamador")

    def test_romper_a_mitad(self) -> None:
        self._los_tres("romper_a_mitad")

    def test_generar_exige_producir(self) -> None:
        fuente = "funcion normal(x) { retorna x }\ngenerar normal(1)\n"
        for ejecutar in (ejecutar_arbol, ejecutar_vm):
            with self.subTest(motor=ejecutar.__name__):
                with self.assertRaises(ErrorJP):
                    ejecutar(fuente)

    def test_llamar_generador_sin_generar_falla(self) -> None:
        fuente = "funcion g1() { producir 1 }\ng1()\n"
        for ejecutar in (ejecutar_arbol, ejecutar_vm):
            with self.subTest(motor=ejecutar.__name__):
                with self.assertRaises(ErrorJP):
                    ejecutar(fuente)

    def test_producir_fuera_de_generador(self) -> None:
        fuente = "producir 1\n"
        for ejecutar in (ejecutar_arbol, ejecutar_vm):
            with self.subTest(motor=ejecutar.__name__):
                with self.assertRaises(ErrorJP):
                    ejecutar(fuente)

    def test_siguiente_exige_generador(self) -> None:
        fuente = "siguiente(5)\n"
        for ejecutar in (ejecutar_arbol, ejecutar_vm):
            with self.subTest(motor=ejecutar.__name__):
                with self.assertRaises(ErrorJP):
                    ejecutar(fuente)


if __name__ == "__main__":
    unittest.main()
