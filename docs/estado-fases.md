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

## En curso (actualizado 2026-12-13)
- **F8** (v2.2): Rendimiento — avances del plan 8:
  - Paso 1-3b: superinstrucciones, LLAMAR_DIRECTO con caché inline, AOT por
    función en C con deopt y modo flotante.
  - Paso 4: GC generacional (minor 1 MB, mayor 8 MB, barrera de escritura en
    los 15 sitios que escriben valores). fib(35): 877 ms → ~84-92 ms.
  - Paso 5: gatillo de GC en `nuevo_texto_largo` (el texto es la asignación
    más común) y auditoría de nativas: los objetos construidos por partes
    (separar, json, csv, regex, servidor HTTP, iteración de texto) se apoyan
    en la pila como raíces.
  - NaN-boxing descartado: con int64 completo es imposible en 8 bytes
    (dobles + int64 + punteros > 2^64 patrones); los tests usan 10^18.
  - Medición contra C -O2 (fib(35), mediana de 51 pares intercalados):
    C ~24 ms, jpvm ~72 ms → **~3.0x, en la puerta**.
  - Paso 6: dos optimizaciones del codegen AOT:
    - Forwarding de cargas: si el valor está en rax (tienda adyacente al
      mismo slot), la recarga se elimina; y la tienda de un temporal cuyo
      único consumo se resolvió con rax es muerta y no se emite (tienda
      diferida: se materializa solo antes de cualquier otra emisión; DUP y
      los destinos de rama la fuerzan).
    - Superinstrucciones LOCAL_CMP_*_F (opcodes 80-85): 'local cmp const,
      salta' fusiona GET_LOCAL+CONST_I+comparación+SALTO_FALSO en una
      instrucción; en el AOT es `cmp [slot], imm32` + salto. Emitida por los
      dos compiladores (C y Python) con paridad .jpb verificada.
- **F9** (v3.0): Interfaz y 2D vía SDL/FFI (opcional) — pendiente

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
