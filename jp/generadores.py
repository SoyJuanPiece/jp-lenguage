"""Generadores de JP (`generar f(...)` + `producir`).

El objeto `GeneradorJP` es el mismo valor para los tres motores de Python
(árbol, VM) y para la nativa `siguiente()`. El cuerpo del generador corre en
un hilo propio: `producir` entrega el valor por una cola y aparca el hilo
hasta la próxima `siguiente()`. Así ningún motor necesita corutinas reales.

El consumidor puede ser:
  - `siguiente(gen)`: devuelve el valor cedido, o nulo si terminó.
  - `para v en gen`: usa `__iter__`/`__next__` (StopIteration al terminar).

Los errores del cuerpo se propagan en el `siguiente()` que los tocó.
"""

from __future__ import annotations

import queue
import threading

from .errores import ErrorEjecucion


class _GeneradorCerrado(Exception):
    """Excepción interna para desenrollar el hilo del generador."""


class GeneradorJP:
    """Un generador suspendible. Lo crean los motores con un `cuerpo`:

        cuerpo(ceder)  # corre en el hilo; ceder(valor) aparca el hilo
    """

    def __init__(self, cuerpo, linea: int = 0):
        self._cuerpo = cuerpo
        self.linea = linea
        self.estado = "nuevo"  # nuevo | suspendido | corriendo | terminado
        self._pedidos: queue.Queue = queue.Queue()
        self._salida: queue.Queue = queue.Queue()
        self._hilo: threading.Thread | None = None

    # ---------------- protocolo de iteración ----------------

    def __iter__(self) -> "GeneradorJP":
        return self

    def __next__(self) -> object:
        if self.estado == "terminado":
            raise StopIteration
        valor = self.siguiente()
        if valor is _FIN:
            raise StopIteration
        return valor

    # ---------------- consumo ----------------

    def siguiente(self) -> object:
        """Devuelve el próximo valor cedido, o _FIN (nulo en JP) si terminó."""
        if self.estado == "terminado":
            return _FIN
        if self.estado == "corriendo":
            raise ErrorEjecucion(
                "el generador ya está corriendo: no puede reanudarse desde dentro", self.linea
            )
        if self.estado == "nuevo":
            self._hilo = threading.Thread(target=self._correr, daemon=True)
            self.estado = "corriendo"
            self._hilo.start()
        else:
            self.estado = "corriendo"
            self._pedidos.put("sig")
        clase, valor = self._salida.get()
        if clase == "valor":
            self.estado = "suspendido"
            return valor
        self.estado = "terminado"
        if clase == "error":
            raise valor
        return _FIN

    # ---------------- dentro del hilo ----------------

    def _correr(self) -> None:
        try:
            self._cuerpo(self._ceder)
        except _GeneradorCerrado:
            return
        except ErrorEjecucion as error:
            self._salida.put(("error", error))
            return
        except Exception as error:  # defensivo: nunca colgar al consumidor
            self._salida.put(("error", ErrorEjecucion(str(error), self.linea)))
            return
        self._salida.put(("fin", None))

    def _ceder(self, valor: object) -> None:
        self._salida.put(("valor", valor))
        if self._pedidos.get() == "cerrar":
            raise _GeneradorCerrado()


# Centinela interno de fin (se publica como nulo en `siguiente()`).
_FIN = object()


def siguiente_generador(gen: object) -> object:
    """La nativa `siguiente(gen)`: el valor cedido, o nulo al terminar."""
    if not isinstance(gen, GeneradorJP):
        raise ErrorEjecucion(
            "siguiente() espera un generador (crea uno con 'generar f(...)')"
        )
    valor = gen.siguiente()
    return None if valor is _FIN else valor
