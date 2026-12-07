/* ============================================================================
 * jp.h — API pública para incrustar el runtime de JP como biblioteca.
 *
 * Esta cabecera es el contrato estable entre `libjp` y cualquier lenguaje
 * anfitrión (C, C++, Rust, Node.js, Python...). No incluye detalles internos
 * de la VM, del GC ni del formato de bytecode: todo se maneja con punteros
 * opacos (`JP_VM`, `JP_Value`) y códigos de estado.
 *
 * Reglas de propiedad:
 *   - Los `JP_Value *` creados por `jp_value_new_*`, `jp_eval`, `jp_call` o
 *     `jp_global_get` son del llamador y deben liberarse con
 *     `jp_value_release`.
 *   - Los valores que recibe un callback anfitrión (`argv`) son prestados:
 *     solo son válidos durante la llamada y NO deben liberarse.
 *   - `jp_value_as_text` devuelve una vista UTF-8 válida mientras el handle
 *     siga vivo y no se destruya la VM.
 *   - Un handle pertenece a una VM. Usarlo con otra VM devuelve
 *     `JP_ERROR_STATE`; liberarlo con otra VM no hace nada.
 *   - Destruir una VM invalida todos sus handles. Libéralos antes.
 *
 * Hilos: una VM tiene afinidad al hilo que la creó. Las llamadas a la API
 * desde otro hilo devuelven `JP_ERROR_STATE`. VMs independientes pueden vivir
 * en hilos distintos. No se comparte una VM entre hilos.
 *
 * Errores: ninguna función pública hace `longjmp` sobre el marco del
 * llamador. Los errores internos se convierten en `JP_Status` + `JP_Error`.
 * ==========================================================================*/

#ifndef JP_H
#define JP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ ABI */

#define JP_API_VERSION 1u
#define JP_ERROR_MESSAGE_MAX 512u

#if defined(_WIN32)
#  if defined(JP_BUILD_SHARED)
#    define JP_API __declspec(dllexport)
#  elif defined(JP_USE_SHARED)
#    define JP_API __declspec(dllimport)
#  else
#    define JP_API
#  endif
#elif defined(__GNUC__) || defined(__clang__)
#  define JP_API __attribute__((visibility("default")))
#else
#  define JP_API
#endif

typedef struct JP_VM JP_VM;
typedef struct JP_Value JP_Value;

typedef enum JP_Status {
    JP_OK = 0,
    JP_ERROR_ARGUMENT = 1,
    JP_ERROR_PARSE = 2,
    JP_ERROR_RUNTIME = 3,
    JP_ERROR_TYPE = 4,
    JP_ERROR_MEMORY = 5,
    JP_ERROR_IO = 6,
    JP_ERROR_UNSUPPORTED = 7,
    JP_ERROR_STATE = 8,
    JP_ERROR_INTERNAL = 9
} JP_Status;

typedef struct JP_Error {
    int32_t code;                 /* JP_Status */
    uint32_t line;                /* 1-based; 0 si no aplica */
    uint32_t column;              /* 1-based; 0 si no aplica */
    char message[JP_ERROR_MESSAGE_MAX];
} JP_Error;

typedef enum JP_ValueType {
    JP_VALUE_NULL = 0,
    JP_VALUE_BOOL = 1,
    JP_VALUE_INT = 2,
    JP_VALUE_DOUBLE = 3,
    JP_VALUE_TEXT = 4,
    JP_VALUE_LIST = 5,
    JP_VALUE_DICT = 6,
    JP_VALUE_FUNCTION = 7,
    JP_VALUE_POINTER = 8,
    JP_VALUE_OTHER = 9
} JP_ValueType;

/* Capacidades declaradas por esta compilación. */
#define JP_CAP_MULTI_VM        (1u << 0)
#define JP_CAP_BYTECODE        (1u << 1)
#define JP_CAP_HOST_FUNCTIONS  (1u << 2)
#define JP_CAP_FFI             (1u << 3)
#define JP_CAP_VALUE_HANDLES   (1u << 4)

/* ------------------------------------------------------- versiones */

JP_API uint32_t jp_api_version(void);
JP_API const char *jp_runtime_version(void);
JP_API uint32_t jp_runtime_capabilities(void);

/* ------------------------------------------------- runtime / VM */

/* Crea una VM independiente. `out_vm` debe ser distinto de NULL.
 * `error` puede ser NULL. La VM nace sin programa cargado. */
JP_API JP_Status jp_vm_create(JP_VM **out_vm, JP_Error *error);

/* Destruye la VM y libera todo su estado. Los handles vivos quedan
 * invalidados; libéralos antes de llamar aquí. */
JP_API void jp_vm_destroy(JP_VM *vm);

/* Borra el programa cargado y deja la VM como recién creada, conservando
 * las funciones anfitrionas registradas. Falla si hay handles vivos. */
JP_API JP_Status jp_vm_reset(JP_VM *vm, JP_Error *error);

/* Copia los argumentos de programa (`argumentos()`). Los buffers se copian;
 * el llamador conserva la propiedad de `argv`. */
JP_API JP_Status jp_vm_set_args(JP_VM *vm, int32_t argc, const char *const *argv,
                                JP_Error *error);

/* ------------------------------------------------- compilación */

typedef struct JP_Buffer {
    uint8_t *data;
    size_t length;
} JP_Buffer;

/* Compila fuente JP a bytecode .jpb. `filename` se usa para resolver
 * `importar` y para los mensajes de error; puede ser NULL.
 * El buffer resultante se libera con `jp_buffer_free`. */
JP_API JP_Status jp_compile(JP_VM *vm, const char *source, size_t length,
                            const char *filename, JP_Buffer *out_buffer,
                            JP_Error *error);

JP_API void jp_buffer_free(JP_Buffer *buffer);

/* Carga y ejecuta un buffer .jpb ya compilado. Sustituye el programa
 * anterior (que debe estar sin handles vivos). */
JP_API JP_Status jp_run_bytecode(JP_VM *vm, const void *bytecode, size_t length,
                                 JP_Value **out_value, JP_Error *error);

/* Compila y ejecuta una cadena JP. `length` no incluye el NUL; si es 0 se
 * usa strlen(source). El resultado de la última expresión se devuelve en
 * `out_value` (opcional). */
JP_API JP_Status jp_eval(JP_VM *vm, const char *source, size_t length,
                         JP_Value **out_value, JP_Error *error);

/* Carga un archivo .jp (se compila) o .jpb (bytecode). */
JP_API JP_Status jp_load_file(JP_VM *vm, const char *path,
                              JP_Value **out_value, JP_Error *error);

/* ------------------------------------------------- llamadas y globales */

/* Invoca una función JP por nombre. Cada argumento debe pertenecer a `vm`. */
JP_API JP_Status jp_call(JP_VM *vm, const char *name,
                         JP_Value *const *args, uint64_t argc,
                         JP_Value **out_value, JP_Error *error);

/* Lee/escribe un global. `jp_global_set` copia el valor. */
JP_API JP_Status jp_global_get(JP_VM *vm, const char *name,
                               JP_Value **out_value, JP_Error *error);
JP_API JP_Status jp_global_set(JP_VM *vm, const char *name,
                               const JP_Value *value, JP_Error *error);

/* 1 si existe, 0 si no. */
JP_API int jp_function_exists(JP_VM *vm, const char *name);
JP_API int jp_global_exists(JP_VM *vm, const char *name);

/* ------------------------------------------------- valores */

JP_API JP_Status jp_value_new_null(JP_VM *vm, JP_Value **out_value);
JP_API JP_Status jp_value_new_bool(JP_VM *vm, int32_t value, JP_Value **out_value);
JP_API JP_Status jp_value_new_int(JP_VM *vm, int64_t value, JP_Value **out_value);
JP_API JP_Status jp_value_new_double(JP_VM *vm, double value, JP_Value **out_value);
JP_API JP_Status jp_value_new_text(JP_VM *vm, const char *utf8, size_t length,
                                   JP_Value **out_value);
JP_API JP_Status jp_value_new_list(JP_VM *vm, uint64_t capacity, JP_Value **out_value);
JP_API JP_Status jp_value_new_dict(JP_VM *vm, JP_Value **out_value);

JP_API JP_ValueType jp_value_type(JP_VM *vm, const JP_Value *value);

JP_API JP_Status jp_value_as_bool(JP_VM *vm, const JP_Value *value, int32_t *out);
JP_API JP_Status jp_value_as_int(JP_VM *vm, const JP_Value *value, int64_t *out);
JP_API JP_Status jp_value_as_double(JP_VM *vm, const JP_Value *value, double *out);
/* Vista UTF-8 sin copia; válida mientras viva el handle. */
JP_API JP_Status jp_value_as_text(JP_VM *vm, const JP_Value *value,
                                  const char **utf8, size_t *length);

JP_API JP_Status jp_value_list_length(JP_VM *vm, const JP_Value *list, uint64_t *out);
JP_API JP_Status jp_value_list_get(JP_VM *vm, const JP_Value *list, uint64_t index,
                                   JP_Value **out_value);
JP_API JP_Status jp_value_list_set(JP_VM *vm, JP_Value *list, uint64_t index,
                                   const JP_Value *value);
JP_API JP_Status jp_value_list_push(JP_VM *vm, JP_Value *list, const JP_Value *value);

JP_API JP_Status jp_value_dict_length(JP_VM *vm, const JP_Value *dict, uint64_t *out);
JP_API JP_Status jp_value_dict_get(JP_VM *vm, const JP_Value *dict, const char *key,
                                   JP_Value **out_value);
JP_API JP_Status jp_value_dict_set(JP_VM *vm, JP_Value *dict, const char *key,
                                   const JP_Value *value);
/* Lista nueva con las claves (textos) en orden de inserción. */
JP_API JP_Status jp_value_dict_keys(JP_VM *vm, const JP_Value *dict,
                                    JP_Value **out_list);

JP_API void jp_value_release(JP_VM *vm, JP_Value *value);

/* ------------------------------------------------- funciones anfitrionas */

/* Un callback recibe valores prestados en `argv` y devuelve un handle NUEVO
 * en `*result` (o NULL para nulo). El runtime toma propiedad del resultado.
 * Si devuelve un estado distinto de JP_OK, o llama a `jp_error_set`, el error
 * se propaga como error JP atrapable. */
typedef JP_Status (*JP_HostFunction)(JP_VM *vm, int32_t argc,
                                     JP_Value *const *argv,
                                     JP_Value **result,
                                     void *userdata);

JP_API JP_Status jp_register_host_function(JP_VM *vm, const char *name,
                                           JP_HostFunction function,
                                           void *userdata,
                                           void (*finalizer)(void *),
                                           JP_Error *error);
/* Retira la función del espacio de nombres. Si está en ejecución, la llamada
 * actual termina; el finalizador se ejecuta al destruir la VM. */
JP_API JP_Status jp_unregister_host_function(JP_VM *vm, const char *name,
                                             JP_Error *error);

/* Marca un error desde un callback anfitrión. */
JP_API void jp_error_set(JP_VM *vm, JP_Status status, const char *message);

/* ------------------------------------------------- FFI avanzado (opcional) */

/* Tipos FFI soportados para llamadas dinámicas. */
typedef enum JP_FFIType {
    JP_FFI_VOID = 0,
    JP_FFI_BOOL = 1,
    JP_FFI_INT8 = 2,
    JP_FFI_UINT8 = 3,
    JP_FFI_INT16 = 4,
    JP_FFI_UINT16 = 5,
    JP_FFI_INT32 = 6,
    JP_FFI_UINT32 = 7,
    JP_FFI_INT64 = 8,
    JP_FFI_UINT64 = 9,
    JP_FFI_FLOAT = 10,
    JP_FFI_DOUBLE = 11,
    JP_FFI_POINTER = 12,
    JP_FFI_STRING = 13,        /* const char* UTF-8, owned by caller */
    JP_FFI_BUFFER = 14,        /* void* + size_t length */
    JP_FFI_STRUCT = 15         /* by value, requires libffi */
} JP_FFIType;

/* Descripción de un argumento o retorno FFI. */
typedef struct JP_FFIArg {
    JP_FFIType type;
    union {
        int64_t i64;
        uint64_t u64;
        double f64;
        float f32;
        void *ptr;
        struct { const void *data; size_t len; } buf;
        const char *str;
    } value;
} JP_FFIArg;

/* Función de callback C → JP. El usuario proporciona una función C que
 * recibe argumentos ya convertidos y devuelve un resultado convertido. */
typedef void (*JP_FFICallback)(const JP_FFIArg *args, int32_t argc,
                               JP_FFIArg *result, void *userdata);

/* Registra un callback C que puede ser invocado desde JP.
 * Requiere libffi en tiempo de compilación; devuelve JP_ERROR_UNSUPPORTED
 * si no está disponible. */
JP_API JP_Status jp_ffi_register_callback(JP_VM *vm, const char *name,
                                          const JP_FFIArg *arg_types, int32_t argc,
                                          JP_FFIType return_type,
                                          JP_FFICallback callback,
                                          void *userdata,
                                          void (*finalizer)(void *),
                                          JP_Error *error);

/* Libera recursos de un callback registrado. */
JP_API JP_Status jp_ffi_unregister_callback(JP_VM *vm, const char *name,
                                            JP_Error *error);

/* Llama a una función C por nombre de biblioteca y símbolo, con tipos
 * descritos en tiempo de ejecución. Requiere libffi; sin él devuelve
 * JP_ERROR_UNSUPPORTED. */
JP_API JP_Status jp_ffi_call(JP_VM *vm, const char *library, const char *symbol,
                             const JP_FFIArg *args, int32_t argc,
                             JP_FFIType return_type,
                             JP_FFIArg *result,
                             JP_Error *error);

/* ------------------------------------------------- C → JP callbacks */

/* Firma soportada para callbacks C → JP.
 * El callback recibe argumentos como valores JP y devuelve un valor JP.
 * La VM debe estar viva y en el mismo hilo. */
typedef JP_Status (*JP_CallbackFunction)(JP_VM *vm, int32_t argc,
                                          JP_Value *const *argv,
                                          JP_Value **result,
                                          void *userdata);

/* Crea un callback invocable desde C que llama a una función JP.
 * `function_name`: nombre de la función JP en la VM.
 * `callback`: función C que se llama (wrapper genérico).
 * `userdata`: datos de usuario pasados al callback.
 * `finalizer`: llamado al destruir el callback.
 * Devuelve un handle opaco que puede usarse como puntero de función C
 * con la firma `JP_CallbackFunction`.
 * NOTA: sin libffi, esto devuelve un handle que debe invocarse vía
 * `jp_callback_invoke`, no un puntero de función C real. */
typedef struct JP_Callback JP_Callback;

JP_API JP_Status jp_callback_create(JP_VM *vm, const char *function_name,
                                    JP_CallbackFunction callback,
                                    void *userdata,
                                    void (*finalizer)(void *),
                                    JP_Callback **out_callback,
                                    JP_Error *error);

/* Invoca un callback creado con jp_callback_create. */
JP_API JP_Status jp_callback_invoke(JP_Callback *callback, int32_t argc,
                                    JP_Value *const *argv,
                                    JP_Value **result,
                                    JP_Error *error);

/* Destruye un callback y libera sus recursos. */
JP_API void jp_callback_destroy(JP_Callback *callback);

#ifdef __cplusplus
}
#endif

#endif /* JP_H */
