# Estado de Fases — JP Lenguage

## Completadas
- **F2** (v1.41): Generadores — `generar f(args)` + `producir`, consumo con `para ... en` y `siguiente(gen)`, en los tres motores (árbol, VM, motor C); bytecode `.jpb` v3 con flag `es_generador` ✅
- **F0** (v1.35): Cimientos, medidor de cobertura ✅
- **F1** (v1.36): Ergonomía diaria (comprensiones, rebanadas, enumerar, zip) ✅
- **F3** (v1.37): FFI completo — tipos, dlopen, callbacks C API, CI libffi, 13 ejemplos ✅
- **F4** (v1.39): HTTP completo — `http_get`, `http_post`, `servir()` (servidor HTTP con función JP, hilos propios y diccionario de petición/respuesta) y `correo()` (SMTP con modo sin servidor) ✅
- **F5** (v1.40): Concurrencia — `tarea()`/`esperar()`/`crear_canal()` con alias `tarea`/`canal`, y VMs hijas por hilo (cada tarea corre con su propia pila de marcos, programa y nativas compartidos, globales compartidos y GC apagado) ✅

## Parcial
- **F6** (v2.0): Paquetes — versiones (`paquete@1.2.3`, etiquetas de GitHub) y `jp.lock` con hashes; falta registro remoto y binarios precompilados
- **F7** (v2.1): SQLite via FFI ✅ — bignums y decimal pendientes

## Pendientes (actualizado)
- **F8** (v2.2): Rendimiento (AOT, GC generacional) — fib(35) sigue ~45x del C -O2, el límite de la puerta es 3x
- **F9** (v3.0): Interfaz y 2D vía SDL/FFI (opcional)

## Estado del medidor (2026-12-11)
`python herramientas/cobertura.py` → **9/11 dominios cubiertos**. Los dos que
faltan (Rendimiento, Escritorio) requieren el trabajo de F8/F9 del plan.

## Lo que se puede hacer hoy
- Generadores perezosos (`generar`/`producir`, `para v en gen`, `siguiente(gen)`)
- Scripts, automatización, CLI tools, correo
- Análisis de datos, estadística, matrices
- Cálculo numérico (2.7x CPython)
- FFI a cualquier biblioteca C (libm, libc, libcurl)
- Web completo: `http_get`/`http_post` + `servir()` con biblioteca/web.jp
- Concurrencia: tareas con canales y cancelación
- IA básica (perceptrón, sigmoide)
- Biblioteca estándar (colecciones, texto, listas)
- Ejecutables independientes (binarios ELF)
- Bindings Python y C API
