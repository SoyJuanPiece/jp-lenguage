"""Binding mínimo de JP sobre libjp (API C).

Carga ``libjp.so``/``libjp.dylib``/``jp.dll`` y expone las operaciones básicas
de la API pública C. Es una prueba de que la biblioteca embebible funciona
desde Python; no sustituye al motor histórico de JP.
"""
from __future__ import annotations

import ctypes
import os
from ctypes import (POINTER, c_char_p, c_int, c_int32, c_int64, c_size_t,
                    c_uint32, c_uint64, c_void_p, Structure)
from pathlib import Path


class JPError(Structure):
    _fields_ = [
        ("code", c_int32),
        ("line", c_uint32),
        ("column", c_uint32),
        ("message", ctypes.c_char * 512),
    ]


def _cargar_libjp() -> ctypes.CDLL:
    candidatos = []
    raiz = Path(__file__).resolve().parents[1]
    candidatos.append(raiz / "libjp.so")
    candidatos.append(raiz / "libjp.dylib")
    candidatos.append(raiz / "libjp.dll")
    candidatos.append(Path("libjp.so"))
    for c in candidatos:
        if c.exists():
            return ctypes.CDLL(str(c))
    # intenta por nombre del sistema
    return ctypes.CDLL("jp")


_lib = _cargar_libjp()

_lib.jp_api_version.restype = c_uint32
_lib.jp_api_version.argtypes = []

_lib.jp_runtime_version.restype = c_char_p
_lib.jp_runtime_version.argtypes = []

_lib.jp_vm_create.restype = c_int
_lib.jp_vm_create.argtypes = [POINTER(c_void_p), POINTER(JPError)]

_lib.jp_vm_destroy.restype = None
_lib.jp_vm_destroy.argtypes = [c_void_p]

_lib.jp_eval.restype = c_int
_lib.jp_eval.argtypes = [c_void_p, c_char_p, c_size_t, POINTER(c_void_p), POINTER(JPError)]

_lib.jp_value_as_int.restype = c_int
_lib.jp_value_as_int.argtypes = [c_void_p, c_void_p, POINTER(c_int64)]

_lib.jp_value_as_text.restype = c_int
_lib.jp_value_as_text.argtypes = [c_void_p, c_void_p, POINTER(c_char_p), POINTER(c_size_t)]

_lib.jp_value_release.restype = None
_lib.jp_value_release.argtypes = [c_void_p, c_void_p]


class JPVM:
    def __init__(self):
        self._vm = c_void_p()
        err = JPError()
        if _lib.jp_vm_create(ctypes.byref(self._vm), ctypes.byref(err)) != 0:
            raise RuntimeError(err.message.decode("utf-8", "replace"))
        self._vivo = True

    def evaluar(self, fuente: str) -> object:
        out = c_void_p()
        err = JPError()
        st = _lib.jp_eval(self._vm, fuente.encode("utf-8"), 0, ctypes.byref(out), ctypes.byref(err))
        if st != 0:
            raise RuntimeError(err.message.decode("utf-8", "replace"))
        # intenta entero, luego texto
        valor = out
        iv = c_int64()
        if _lib.jp_value_as_int(self._vm, valor, ctypes.byref(iv)) == 0:
            res = iv.value
        else:
            ptr = c_char_p()
            ln = c_size_t()
            if _lib.jp_value_as_text(self._vm, valor, ctypes.byref(ptr), ctypes.byref(ln)) == 0:
                res = ptr.value.decode("utf-8") if ptr.value is not None else ""
            else:
                res = None
        _lib.jp_value_release(self._vm, valor)
        return res

    def cerrar(self):
        if self._vivo:
            _lib.jp_vm_destroy(self._vm)
            self._vivo = False

    def __enter__(self):
        return self

    def __exit__(self, *a):
        self.cerrar()


def version_api() -> int:
    return int(_lib.jp_api_version())


def version_runtime() -> str:
    return _lib.jp_runtime_version().decode("utf-8")
