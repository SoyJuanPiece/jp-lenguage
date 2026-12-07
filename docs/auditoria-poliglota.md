# Auditoría políglota de JP

Fecha de esta auditoría: 2026-12-04. Rama: `main` (commit base `0cccccc`).
Motor de referencia: C (`motor-c/jpvm.c`). Python congelado como referencia histórica.

## 1. Estado real encontrado

JP ya tiene un runtime C completo e independiente de Python:

- Frontend C: `motor-c/lexer.c`, `parser.c`, `ast.c`, `compilar.c` (lexer, parser, AST, compilador a `.jpb`).
- VM C11: `motor-c/jpvm.c` (bytecode `JPB1`, GC mark-and-sweep, closures, módulos, FFI `externo`, JIT nativo en Python no aplica al motor C).
- CLI: `jp/cli.py` envuelve el motor C (`jp --c`, `--compilar`, `--binario`).
- API pública C nueva: `include/jp.h` + implementación en `motor-c/jpvm.c` (`JP_VM`, `JP_Value`, handles, host functions, compile/run, globales, valores, listas, diccionarios).
- Bibliotecas generadas en este trabajo: `libjp.so`, `libjp.a` (Linux x86_64).
- Pruebas: `motor-c/jpapi_test.c` (checks de API) + suite Python `tests.test_motor_c`, `tests.test_frontend_c`, `tests.test_lexer_c`.

## 2. Arquitectura presente

| Componente | Ruta | Responsabilidad |
|---|---|---|
| API pública C | `include/jp.h` | Contrato ABI, handles, errores, VM |
| Runtime VM C | `motor-c/jpvm.c` | Estado de VM, GC, ejecución, API C, FFI, host functions |
| Frontend C | `motor-c/lexer.c`, `parser.c`, `ast.c`, `compilar.c` | Lexer, parser, AST, compilador `.jpb` |
| CLI | `jp/cli.py` | Entrada de usuario, invoca motor C |
| Paquete Python | `jp/` | Implementación histórica (congelada) |
| Pruebas | `tests/`, `motor-c/jpapi_test.c` | Paridad y API |

## 3. Variables globales y obstáculos para embebido

- Se eliminó el `vm_global` único: ahora `vm` es `_Thread_local` y cada `JP_VM` es una instancia independiente.
- El estado mutable (pila, globales, módulos, GC, errores, FFI, host functions) vive en `JP_VM`.
- Sigue existiendo estado global inmutable (tablas de lexer/parser) y `_Thread_local` para enrutado; no se ha validado concurrencia real con ThreadSanitizer.
- Los handles (`JP_Value`) son raíces del GC y se liberan con `jp_value_release`; destruir la VM invalida handles.
- FFI (`externo`) sigue usando un máximo fijo de argumentos (`ARGS_EXTERNOS_MAX 6`) y no usa `libffi`.

## 4. Pruebas ejecutadas y resultados

Entorno: Linux x86_64, GCC 14.3.0 (`/nix/store/...-gcc-wrapper-14.3.0/bin/gcc`), Python 3.12.8, Node 22.16.0. Sin `cmake`, `make`, `ar` en PATH (se usó `ar` de binutils).

- `gcc ... jpapi_test.c` → `jpapi: todos los checks pasaron`, exit 0.
- Suite Python: `tests.test_motor_c`, `tests.test_frontend_c`, `tests.test_lexer_c` → 17 OK (1 skipped).
- ASan/UBSan sobre `jpapi`: sin errores ni fugas tras las correcciones de `jp_vm_destroy` y `jp_eval`/`jp_call`.
- Enlace externo: programa C mínimo enlaza `libjp.so` y ejecuta `sumar(20,22)` → 42.
- No se ejecutaron bindings (no existen), WASM, Rust, C++, Node native, ni CI.

## 5. Diferencias de semántica entre motores

- El motor C es la referencia desde v1.35; Python se congela.
- Enteros: 64 bits en C; arbitrarios en Python (diferencia documentada).
- El JIT nativo (`jp/nativo.py`) es solo Python y no aplica al motor C.

## 6. Riesgos de memoria, GC, FFI y concurrencia

- FFI no usa `libffi` (no disponible en este entorno): firmas fijas, máximo 6 argumentos, sin structs por valor, sin callbacks C→JP y sin argumentos `numero` (double) por ABI.
- No se ha ejecutado ThreadSanitizer; la afinidad de hilo se declara pero no se prueba.
- Handles de otra VM se detectan (`JP_ERROR_STATE`).
- Sin fuzzing ni CI multiplataforma ejecutado en este entorno.

## 7. Plan actualizado con estado

### Fase 0 — Auditoría
- [x] Inspección del repositorio y estado real.
- [x] Documento de auditoría creado (`docs/auditoria-poliglota.md`).
- [ ] `docs/arquitectura-runtime.md`, `api-c.md`, etc. (pendientes).

### Fase 1 — Runtime C + API C + libjp
- [x] API pública C (`include/jp.h`) con VM, eval, call, valores, globales, host functions.
- [x] `libjp.so` y `libjp.a` generadas y probadas (Linux x86_64).
- [x] Programa C externo enlaza y ejecuta JP.
- [x] Aislamiento básico de dos VMs (jpapi_test).
- [x] Handles como raíces GC.
- [x] ASan/UBSan sin fugas en jpapi.
- [ ] CMakeLists (creado, no verificado: sin `cmake` en este entorno).
- [ ] Makefile con targets `libjp` (añadido).
- [x] Multi-VM en hilos diferentes (probado con 4 VMs en pthreads: OK).
- [x] Documentación de ABI y ownership (header `include/jp.h` + este documento).
- [x] Binding Python mínimo sobre `libjp` (`jp/runtime_c.py`, probado: eval entero/texto).

### Fase 2 — FFI profesional
- [ ] Evaluación/integración de `libffi` (no implementado).
- [ ] Tipos FFI completos (solo enteros/texto/puntero/bool).
- [ ] Callbacks C→JP (no implementado).
- [ ] Estructuras por valor (no implementado).

### Fases 3–7 — Bindings
- [ ] Python binding real sobre `libjp` (solo motor histórico).
- [ ] Node.js binding (no existe).
- [ ] Rust binding (no existe, sin toolchain en este entorno).
- [ ] C++ wrapper (no existe, sin compilador C++ en este entorno).

### Fase 8 — WebAssembly/WASI
- [ ] No implementado ni probado.

### Fases 9–10 — IR y backends
- [ ] No implementado.

### Fases 11–12 — Distribución y concurrencia
- [ ] No implementado.

## 8. Limitaciones pendientes

- No hay `cmake`, `make`, compilador C++ ni Rust en este entorno; CMakeLists y bindings no se verificaron.
- No se ejecutó CI ni ThreadSanitizer.
- El plan maestro completo (Fases 0–12) no está terminado; solo Fase 1 avanzó sustancialmente.
- No se afirma soporte de Node, Rust, C++, WASM, backends ni FFI avanzado.
