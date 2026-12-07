# Estado de Fases — JP Lenguage

## Completadas
- **F0** (v1.35): Cimientos, medidor de cobertura ✅
- **F1** (v1.36): Ergonomía diaria (comprensiones, rebanadas, enumerar, zip) ✅
- **F3** (v1.37): FFI base — tipos, dlopen, callbacks C API, CI libffi ✅

## En progreso (WIP)
- **F2** (v1.38): Generadores — frontend completo (lexer/parser/compiler), VM pendiente (coroutines)
- **F4** (v1.39): Red — example HTTP via libcurl FFI, CI workflow

## Pendientes
- **F5** (v1.40): Concurrencia (hilos, canales, cancelación)
- **F6** (v2.0): Paquetes y ecosistema
- **F7** (v2.1): Datos y números (bignums, decimal, SQLite)
- **F8** (v2.2): Rendimiento (AOT, GC generacional)
- **F9** (v3.0): Interfaz y 2D (opcional)

## Bloqueadores técnicos
- F2: VM necesita coroutines (semanas)
- F3: Structs por valor y callbacks como punteros C requieren libffi en runtime
- F4: Requiere libcurl en el sistema (disponible en CI)
- F5-F9: Requieren implementación mayor (meses)
