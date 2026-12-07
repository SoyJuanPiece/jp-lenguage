"""Binding completo de JP sobre libjp (API C pública).

Carga ``libjp.so``/``libjp.dylib``/``jp.dll`` y expone la API pública C
completa: VM, valores, globales, funciones anfitrionas, callbacks, FFI.
"""
from __future__ import annotations

import ctypes
import os
import sys
from ctypes import (POINTER, c_char_p, c_int, c_int32, c_int64, c_size_t,
                    c_uint32, c_uint64, c_void_p, c_double, c_float,
                    Structure, CFUNCTYPE, py_object)
from pathlib import Path
from typing import Any, Callable, Optional, Sequence, Union, List, Dict


class JPError(Structure):
    _fields_ = [
        ("code", c_int32),
        ("line", c_uint32),
        ("column", c_uint32),
        ("message", ctypes.c_char * 512),
    ]


class JPBuffer(Structure):
    _fields_ = [
        ("data", c_void_p),
        ("length", c_size_t),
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
    return ctypes.CDLL("jp")


_lib = _cargar_libjp()

# Versiones y capacidades
_lib.jp_api_version.restype = c_uint32
_lib.jp_api_version.argtypes = []

_lib.jp_runtime_version.restype = c_char_p
_lib.jp_runtime_version.argtypes = []

_lib.jp_runtime_capabilities.restype = c_uint32
_lib.jp_runtime_capabilities.argtypes = []

# VM
_lib.jp_vm_create.restype = c_int
_lib.jp_vm_create.argtypes = [POINTER(c_void_p), POINTER(JPError)]

_lib.jp_vm_destroy.restype = None
_lib.jp_vm_destroy.argtypes = [c_void_p]

_lib.jp_vm_reset.restype = c_int
_lib.jp_vm_reset.argtypes = [c_void_p, POINTER(JPError)]

_lib.jp_vm_set_args.restype = c_int
_lib.jp_vm_set_args.argtypes = [c_void_p, c_int32, POINTER(c_char_p), POINTER(JPError)]

# Compilación y ejecución
_lib.jp_compile.restype = c_int
_lib.jp_compile.argtypes = [c_void_p, c_char_p, c_size_t, c_char_p, POINTER(JPBuffer), POINTER(JPError)]

_lib.jp_buffer_free.restype = None
_lib.jp_buffer_free.argtypes = [POINTER(JPBuffer)]

_lib.jp_run_bytecode.restype = c_int
_lib.jp_run_bytecode.argtypes = [c_void_p, c_void_p, c_size_t, POINTER(c_void_p), POINTER(JPError)]

_lib.jp_eval.restype = c_int
_lib.jp_eval.argtypes = [c_void_p, c_char_p, c_size_t, POINTER(c_void_p), POINTER(JPError)]

_lib.jp_load_file.restype = c_int
_lib.jp_load_file.argtypes = [c_void_p, c_char_p, POINTER(c_void_p), POINTER(JPError)]

# Llamadas y globales
_lib.jp_call.restype = c_int
_lib.jp_call.argtypes = [c_void_p, c_char_p, POINTER(c_void_p), c_uint64, POINTER(c_void_p), POINTER(JPError)]

_lib.jp_global_get.restype = c_int
_lib.jp_global_get.argtypes = [c_void_p, c_char_p, POINTER(c_void_p), POINTER(JPError)]

_lib.jp_global_set.restype = c_int
_lib.jp_global_set.argtypes = [c_void_p, c_char_p, c_void_p, POINTER(JPError)]

_lib.jp_function_exists.restype = c_int
_lib.jp_function_exists.argtypes = [c_void_p, c_char_p]

_lib.jp_global_exists.restype = c_int
_lib.jp_global_exists.argtypes = [c_void_p, c_char_p]

# Valores
_lib.jp_value_new_null.restype = c_int
_lib.jp_value_new_null.argtypes = [c_void_p, POINTER(c_void_p)]

_lib.jp_value_new_bool.restype = c_int
_lib.jp_value_new_bool.argtypes = [c_void_p, c_int32, POINTER(c_void_p)]

_lib.jp_value_new_int.restype = c_int
_lib.jp_value_new_int.argtypes = [c_void_p, c_int64, POINTER(c_void_p)]

_lib.jp_value_new_double.restype = c_int
_lib.jp_value_new_double.argtypes = [c_void_p, c_double, POINTER(c_void_p)]

_lib.jp_value_new_text.restype = c_int
_lib.jp_value_new_text.argtypes = [c_void_p, c_char_p, c_size_t, POINTER(c_void_p)]

_lib.jp_value_new_list.restype = c_int
_lib.jp_value_new_list.argtypes = [c_void_p, c_uint64, POINTER(c_void_p)]

_lib.jp_value_new_dict.restype = c_int
_lib.jp_value_new_dict.argtypes = [c_void_p, POINTER(c_void_p)]

_lib.jp_value_type.restype = c_int
_lib.jp_value_type.argtypes = [c_void_p, c_void_p]

_lib.jp_value_as_bool.restype = c_int
_lib.jp_value_as_bool.argtypes = [c_void_p, c_void_p, POINTER(c_int32)]

_lib.jp_value_as_int.restype = c_int
_lib.jp_value_as_int.argtypes = [c_void_p, c_void_p, POINTER(c_int64)]

_lib.jp_value_as_double.restype = c_int
_lib.jp_value_as_double.argtypes = [c_void_p, c_void_p, POINTER(c_double)]

_lib.jp_value_as_text.restype = c_int
_lib.jp_value_as_text.argtypes = [c_void_p, c_void_p, POINTER(c_char_p), POINTER(c_size_t)]

# Listas
_lib.jp_value_list_length.restype = c_int
_lib.jp_value_list_length.argtypes = [c_void_p, c_void_p, POINTER(c_uint64)]

_lib.jp_value_list_get.restype = c_int
_lib.jp_value_list_get.argtypes = [c_void_p, c_void_p, c_uint64, POINTER(c_void_p)]

_lib.jp_value_list_set.restype = c_int
_lib.jp_value_list_set.argtypes = [c_void_p, c_void_p, c_uint64, c_void_p]

_lib.jp_value_list_push.restype = c_int
_lib.jp_value_list_push.argtypes = [c_void_p, c_void_p, c_void_p]

# Diccionarios
_lib.jp_value_dict_length.restype = c_int
_lib.jp_value_dict_length.argtypes = [c_void_p, c_void_p, POINTER(c_uint64)]

_lib.jp_value_dict_get.restype = c_int
_lib.jp_value_dict_get.argtypes = [c_void_p, c_void_p, c_char_p, POINTER(c_void_p)]

_lib.jp_value_dict_set.restype = c_int
_lib.jp_value_dict_set.argtypes = [c_void_p, c_void_p, c_char_p, c_void_p]

_lib.jp_value_dict_keys.restype = c_int
_lib.jp_value_dict_keys.argtypes = [c_void_p, c_void_p, POINTER(c_void_p)]

_lib.jp_value_release.restype = None
_lib.jp_value_release.argtypes = [c_void_p, c_void_p]

# Funciones anfitrionas (host functions)
JP_HostFunction = CFUNCTYPE(c_int, c_void_p, c_int32, POINTER(c_void_p), POINTER(c_void_p), c_void_p)

_lib.jp_register_host_function.restype = c_int
_lib.jp_register_host_function.argtypes = [c_void_p, c_char_p, JP_HostFunction, c_void_p, CFUNCTYPE(None, c_void_p), POINTER(JPError)]

_lib.jp_unregister_host_function.restype = c_int
_lib.jp_unregister_host_function.argtypes = [c_void_p, c_char_p, POINTER(JPError)]

_lib.jp_error_set.restype = None
_lib.jp_error_set.argtypes = [c_void_p, c_int, c_char_p]

# Callbacks C -> JP
_lib.jp_callback_create.restype = c_int
_lib.jp_callback_create.argtypes = [c_void_p, c_char_p, JP_HostFunction, c_void_p, CFUNCTYPE(None, c_void_p), POINTER(c_void_p), POINTER(JPError)]

_lib.jp_callback_invoke.restype = c_int
_lib.jp_callback_invoke.argtypes = [c_void_p, c_int32, POINTER(c_void_p), POINTER(c_void_p), POINTER(JPError)]

_lib.jp_callback_destroy.restype = None
_lib.jp_callback_destroy.argtypes = [c_void_p]

# FFI avanzado (stubs)
_lib.jp_ffi_register_callback.restype = c_int
_lib.jp_ffi_register_callback.argtypes = [c_void_p, c_char_p, c_void_p, c_int32, c_int, JP_HostFunction, c_void_p, CFUNCTYPE(None, c_void_p), POINTER(JPError)]

_lib.jp_ffi_unregister_callback.restype = c_int
_lib.jp_ffi_unregister_callback.argtypes = [c_void_p, c_char_p, POINTER(JPError)]

_lib.jp_ffi_call.restype = c_int
_lib.jp_ffi_call.argtypes = [c_void_p, c_char_p, c_char_p, c_void_p, c_int32, c_int, c_void_p, POINTER(JPError)]


# Códigos de error
JP_OK = 0
JP_ERROR_ARGUMENT = 1
JP_ERROR_PARSE = 2
JP_ERROR_RUNTIME = 3
JP_ERROR_TYPE = 4
JP_ERROR_MEMORY = 5
JP_ERROR_IO = 6
JP_ERROR_UNSUPPORTED = 7
JP_ERROR_STATE = 8
JP_ERROR_INTERNAL = 9

# Tipos de valor
JP_VALUE_NULL = 0
JP_VALUE_BOOL = 1
JP_VALUE_INT = 2
JP_VALUE_DOUBLE = 3
JP_VALUE_TEXT = 4
JP_VALUE_LIST = 5
JP_VALUE_DICT = 6
JP_VALUE_FUNCTION = 7
JP_VALUE_POINTER = 8
JP_VALUE_OTHER = 9

# Capacidades
JP_CAP_MULTI_VM = 1 << 0
JP_CAP_BYTECODE = 1 << 1
JP_CAP_HOST_FUNCTIONS = 1 << 2
JP_CAP_FFI = 1 << 3
JP_CAP_VALUE_HANDLES = 1 << 4


class JPException(Exception):
    def __init__(self, status: int, message: str, line: int = 0, column: int = 0):
        self.status = status
        self.line = line
        self.column = column
        super().__init__(message)


def _check_error(err: JPError) -> None:
    if err.code != JP_OK:
        raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)


class JPValue:
    """Wrapper para un valor JP (handle opaco)."""
    
    def __init__(self, vm: "JPVM", handle: c_void_p):
        self._vm = vm
        self._handle = handle
        self._released = False
    
    def release(self) -> None:
        if not self._released and self._handle:
            _lib.jp_value_release(self._vm._vm, self._handle)
            self._handle = c_void_p()
            self._released = True
    
    def __enter__(self):
        return self
    
    def __exit__(self, *args):
        self.release()
    
    def __del__(self):
        self.release()
    
    @property
    def vm(self) -> "JPVM":
        return self._vm
    
    @property
    def handle(self) -> c_void_p:
        return self._handle
    
    def type(self) -> int:
        return _lib.jp_value_type(self._vm._vm, self._handle)
    
    def as_bool(self) -> bool:
        out = c_int32()
        _check_error(JPError())
        _lib.jp_value_as_bool(self._vm._vm, self._handle, ctypes.byref(out))
        return bool(out.value)
    
    def as_int(self) -> int:
        out = c_int64()
        err = JPError()
        st = _lib.jp_value_as_int(self._vm._vm, self._handle, ctypes.byref(out))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        return out.value
    
    def as_double(self) -> float:
        out = c_double()
        err = JPError()
        st = _lib.jp_value_as_double(self._vm._vm, self._handle, ctypes.byref(out))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        return out.value
    
    def as_text(self) -> str:
        ptr = c_char_p()
        ln = c_size_t()
        err = JPError()
        st = _lib.jp_value_as_text(self._vm._vm, self._handle, ctypes.byref(ptr), ctypes.byref(ln))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        if not ptr.value:
            return ""
        return ptr.value[:ln.value].decode("utf-8")
    
    def as_python(self) -> Any:
        """Convierte el valor JP a tipo Python nativo."""
        t = self.type()
        if t == JP_VALUE_NULL:
            return None
        elif t == JP_VALUE_BOOL:
            return self.as_bool()
        elif t == JP_VALUE_INT:
            return self.as_int()
        elif t == JP_VALUE_DOUBLE:
            return self.as_double()
        elif t == JP_VALUE_TEXT:
            return self.as_text()
        elif t == JP_VALUE_LIST:
            return self.as_list()
        elif t == JP_VALUE_DICT:
            return self.as_dict()
        else:
            return repr(self)
    
    def as_list(self) -> List[Any]:
        length = c_uint64()
        err = JPError()
        st = _lib.jp_value_list_length(self._vm._vm, self._handle, ctypes.byref(length))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        
        result = []
        for i in range(length.value):
            elem_handle = c_void_p()
            st = _lib.jp_value_list_get(self._vm._vm, self._handle, i, ctypes.byref(elem_handle))
            if st != JP_OK:
                raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
            result.append(JPValue(self._vm, elem_handle).as_python())
        return result
    
    def as_dict(self) -> Dict[str, Any]:
        length = c_uint64()
        err = JPError()
        st = _lib.jp_value_dict_length(self._vm._vm, self._handle, ctypes.byref(length))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        
        keys_handle = c_void_p()
        st = _lib.jp_value_dict_keys(self._vm._vm, self._handle, ctypes.byref(keys_handle))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        
        keys_obj = JPValue(self._vm, keys_handle)
        keys = keys_obj.as_list()  # This converts keys to Python strings
        
        result = {}
        for key in keys:
            val_handle = c_void_p()
            st = _lib.jp_value_dict_get(self._vm._vm, self._handle, key.encode("utf-8"), ctypes.byref(val_handle))
            if st != JP_OK:
                raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
            result[key] = JPValue(self._vm, val_handle).as_python()
        return result
    
    def list_push(self, item: "JPValue") -> None:
        """Añade un elemento a la lista (modifica in-place)."""
        err = JPError()
        st = _lib.jp_value_list_push(self._vm._vm, self._handle, item._handle)
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
    
    def dict_set(self, key: str, value: "JPValue") -> None:
        """Establece una clave en el diccionario (modifica in-place)."""
        err = JPError()
        st = _lib.jp_value_dict_set(self._vm._vm, self._handle, key.encode("utf-8"), value._handle)
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
    
    def list_get(self, index: int) -> "JPValue":
        """Obtiene un elemento de la lista por índice."""
        out = c_void_p()
        err = JPError()
        st = _lib.jp_value_list_get(self._vm._vm, self._handle, index, ctypes.byref(out))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        return JPValue(self._vm, out)
    
    def dict_get(self, key: str) -> "JPValue":
        """Obtiene un valor del diccionario por clave."""
        out = c_void_p()
        err = JPError()
        st = _lib.jp_value_dict_get(self._vm._vm, self._handle, key.encode("utf-8"), ctypes.byref(out))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        return JPValue(self._vm, out)
    
    def list_length(self) -> int:
        length = c_uint64()
        err = JPError()
        st = _lib.jp_value_list_length(self._vm._vm, self._handle, ctypes.byref(length))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        return length.value
    
    def dict_length(self) -> int:
        length = c_uint64()
        err = JPError()
        st = _lib.jp_value_dict_length(self._vm._vm, self._handle, ctypes.byref(length))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        return length.value
    
    def dict_keys(self) -> List[str]:
        keys_handle = c_void_p()
        err = JPError()
        st = _lib.jp_value_dict_keys(self._vm._vm, self._handle, ctypes.byref(keys_handle))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        return JPValue(self._vm, keys_handle).as_list()


class JPVM:
    """Runtime JP embebible."""
    
    def __init__(self):
        self._vm = c_void_p()
        err = JPError()
        st = _lib.jp_vm_create(ctypes.byref(self._vm), ctypes.byref(err))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        self._closed = False
        self._host_functions = {}  # name -> (callback, userdata, finalizer)
        self._callbacks = {}  # name -> callback handle
    
    def close(self) -> None:
        if not self._closed:
            _lib.jp_vm_destroy(self._vm)
            self._closed = True
    
    def __enter__(self):
        return self
    
    def __exit__(self, *args):
        self.close()
    
    def __del__(self):
        self.close()
    
    @property
    def handle(self) -> c_void_p:
        return self._vm
    
    def reset(self) -> None:
        err = JPError()
        st = _lib.jp_vm_reset(self._vm, ctypes.byref(err))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
    
    def set_args(self, args: Sequence[str]) -> None:
        c_args = (c_char_p * len(args))(*[a.encode("utf-8") for a in args])
        err = JPError()
        st = _lib.jp_vm_set_args(self._vm, len(args), c_args, ctypes.byref(err))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
    
    def compile(self, source: str, filename: Optional[str] = None) -> bytes:
        err = JPError()
        buf = JPBuffer()
        st = _lib.jp_compile(self._vm, source.encode("utf-8"), len(source), 
                            filename.encode("utf-8") if filename else None,
                            ctypes.byref(buf), ctypes.byref(err))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        result = bytes(buf.data[:buf.length])
        _lib.jp_buffer_free(ctypes.byref(buf))
        return result
    
    def run_bytecode(self, bytecode: bytes) -> JPValue:
        out = c_void_p()
        err = JPError()
        st = _lib.jp_run_bytecode(self._vm, bytecode, len(bytecode), ctypes.byref(out), ctypes.byref(err))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        return JPValue(self, out)
    
    def eval(self, source: str) -> Any:
        """Evalúa código JP y devuelve el resultado convertido a Python.
        
        A diferencia de la API C, esta versión libera automáticamente
        el handle interno y devuelve un valor Python nativo.
        """
        out = c_void_p()
        err = JPError()
        st = _lib.jp_eval(self._vm, source.encode("utf-8"), 0, ctypes.byref(out), ctypes.byref(err))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        if not out:
            return None
        val = JPValue(self, out)
        try:
            return val.as_python()
        finally:
            val.release()
    
    def eval_handle(self, source: str) -> JPValue:
        """Evalúa código JP y devuelve el handle JPValue (debe liberarse manualmente)."""
        out = c_void_p()
        err = JPError()
        st = _lib.jp_eval(self._vm, source.encode("utf-8"), 0, ctypes.byref(out), ctypes.byref(err))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        return JPValue(self, out)
    
    def load_file(self, path: str) -> Any:
        out = c_void_p()
        err = JPError()
        st = _lib.jp_load_file(self._vm, path.encode("utf-8"), ctypes.byref(out), ctypes.byref(err))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        if not out:
            return None
        val = JPValue(self, out)
        try:
            return val.as_python()
        finally:
            val.release()
    
    def load_file_handle(self, path: str) -> JPValue:
        out = c_void_p()
        err = JPError()
        st = _lib.jp_load_file(self._vm, path.encode("utf-8"), ctypes.byref(out), ctypes.byref(err))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        return JPValue(self, out)
    
    def call(self, name: str, *args: JPValue) -> Any:
        c_args = (c_void_p * len(args))(*[a._handle for a in args])
        out = c_void_p()
        err = JPError()
        st = _lib.jp_call(self._vm, name.encode("utf-8"), c_args, len(args), ctypes.byref(out), ctypes.byref(err))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        if not out:
            return None
        val = JPValue(self, out)
        try:
            return val.as_python()
        finally:
            val.release()
    
    def call_handle(self, name: str, *args: JPValue) -> JPValue:
        c_args = (c_void_p * len(args))(*[a._handle for a in args])
        out = c_void_p()
        err = JPError()
        st = _lib.jp_call(self._vm, name.encode("utf-8"), c_args, len(args), ctypes.byref(out), ctypes.byref(err))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        return JPValue(self, out)
    
    def get_global(self, name: str) -> Any:
        out = c_void_p()
        err = JPError()
        st = _lib.jp_global_get(self._vm, name.encode("utf-8"), ctypes.byref(out), ctypes.byref(err))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        if not out:
            return None
        val = JPValue(self, out)
        try:
            return val.as_python()
        finally:
            val.release()
    
    def get_global_handle(self, name: str) -> JPValue:
        out = c_void_p()
        err = JPError()
        st = _lib.jp_global_get(self._vm, name.encode("utf-8"), ctypes.byref(out), ctypes.byref(err))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        return JPValue(self, out)
    
    def set_global(self, name: str, value: JPValue) -> None:
        err = JPError()
        st = _lib.jp_global_set(self._vm, name.encode("utf-8"), value._handle, ctypes.byref(err))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
    
    def function_exists(self, name: str) -> bool:
        return bool(_lib.jp_function_exists(self._vm, name.encode("utf-8")))
    
    def global_exists(self, name: str) -> bool:
        return bool(_lib.jp_global_exists(self._vm, name.encode("utf-8")))
    
    # Creación de valores
    def new_null(self) -> JPValue:
        out = c_void_p()
        _lib.jp_value_new_null(self._vm, ctypes.byref(out))
        return JPValue(self, out)
    
    def new_bool(self, value: bool) -> JPValue:
        out = c_void_p()
        _lib.jp_value_new_bool(self._vm, 1 if value else 0, ctypes.byref(out))
        return JPValue(self, out)
    
    def new_int(self, value: int) -> JPValue:
        out = c_void_p()
        _lib.jp_value_new_int(self._vm, value, ctypes.byref(out))
        return JPValue(self, out)
    
    def new_double(self, value: float) -> JPValue:
        out = c_void_p()
        _lib.jp_value_new_double(self._vm, value, ctypes.byref(out))
        return JPValue(self, out)
    
    def new_text(self, value: str) -> JPValue:
        out = c_void_p()
        data = value.encode("utf-8")
        _lib.jp_value_new_text(self._vm, data, len(data), ctypes.byref(out))
        return JPValue(self, out)
    
    def new_list(self, capacity: int = 0) -> JPValue:
        out = c_void_p()
        _lib.jp_value_new_list(self._vm, capacity, ctypes.byref(out))
        return JPValue(self, out)
    
    def new_dict(self) -> JPValue:
        out = c_void_p()
        _lib.jp_value_new_dict(self._vm, ctypes.byref(out))
        return JPValue(self, out)
    
    # Host functions (Python -> JP)
    def register_host_function(self, name: str, func: Callable, userdata: Any = None) -> None:
        def wrapper(vm_ptr, argc, argv_ptr, result_ptr, udata):
            try:
                vm_obj = self  # closure
                argv = []
                for i in range(argc):
                    # Arguments are owned by VM, don't release them
                    arg_val = JPValue(vm_obj, ctypes.cast(argv_ptr[i], c_void_p))
                    arg_val._released = True  # Don't release - VM owns these
                    argv.append(arg_val)
                result = func(*argv)
                if result is None:
                    ctypes.cast(result_ptr, POINTER(c_void_p))[0] = c_void_p()
                elif isinstance(result, JPValue):
                    ctypes.cast(result_ptr, POINTER(c_void_p))[0] = result._handle
                    # Transfer ownership to VM - prevent double release
                    result._handle = c_void_p()
                    result._released = True
                else:
                    # Convert Python value to JP value
                    jp_val = self._python_to_jpvalue(result)
                    ctypes.cast(result_ptr, POINTER(c_void_p))[0] = jp_val._handle
                    jp_val._handle = c_void_p()
                    jp_val._released = True
                return JP_OK
            except JPException as e:
                _lib.jp_error_set(vm_ptr, e.status, e.args[0].encode("utf-8"))
                return e.status
            except Exception as e:
                _lib.jp_error_set(vm_ptr, JP_ERROR_RUNTIME, str(e).encode("utf-8"))
                return JP_ERROR_RUNTIME
        
        c_wrapper = JP_HostFunction(wrapper)
        c_userdata = c_void_p()
        c_finalizer = ctypes.cast(0, ctypes.CFUNCTYPE(None, ctypes.c_void_p))
        
        err = JPError()
        st = _lib.jp_register_host_function(self._vm, name.encode("utf-8"), c_wrapper, c_userdata, c_finalizer, ctypes.byref(err))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        
        self._host_functions[name] = (c_wrapper, c_userdata, c_finalizer)
    
    def unregister_host_function(self, name: str) -> None:
        err = JPError()
        st = _lib.jp_unregister_host_function(self._vm, name.encode("utf-8"), ctypes.byref(err))
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
        if name in self._host_functions:
            del self._host_functions[name]
    
    def _python_to_jpvalue(self, value: Any) -> JPValue:
        if value is None:
            return self.new_null()
        elif isinstance(value, bool):
            return self.new_bool(value)
        elif isinstance(value, int):
            return self.new_int(value)
        elif isinstance(value, float):
            return self.new_double(value)
        elif isinstance(value, str):
            return self.new_text(value)
        elif isinstance(value, list):
            jp_list = self.new_list(len(value))
            for item in value:
                jp_list.list_push(self._python_to_jpvalue(item))
            return jp_list
        elif isinstance(value, dict):
            jp_dict = self.new_dict()
            for k, v in value.items():
                jp_dict.dict_set(k, self._python_to_jpvalue(v))
            return jp_dict
        else:
            raise TypeError(f"Cannot convert {type(value)} to JP value")
    
    # List operations on JPValue
    def list_push(self, list_val: JPValue, item: JPValue) -> None:
        err = JPError()
        st = _lib.jp_value_list_push(self._vm, list_val._handle, item._handle)
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)
    
    def dict_set(self, dict_val: JPValue, key: str, value: JPValue) -> None:
        err = JPError()
        st = _lib.jp_value_dict_set(self._vm, dict_val._handle, key.encode("utf-8"), value._handle)
        if st != JP_OK:
            raise JPException(err.code, err.message.decode("utf-8", "replace"), err.line, err.column)


def version_api() -> int:
    return int(_lib.jp_api_version())


def version_runtime() -> str:
    return _lib.jp_runtime_version().decode("utf-8")


def runtime_capabilities() -> int:
    return int(_lib.jp_runtime_capabilities())