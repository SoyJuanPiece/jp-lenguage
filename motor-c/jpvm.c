/* ============================================================================
 * jpvm — la máquina virtual nativa de JP.
 *
 * Un intérprete de bytecode en C11, sin dependencias (solo libc). Ejecuta
 * blobs .jpb producidos por `jp/compilar_nativo.py` y no necesita Python ni
 * ningún otro lenguaje en tiempo de ejecución: es un binario, como CPython.
 *
 * Diseño:
 *   - Valores de 16 bytes con etiqueta (nulo/booleano/entero/decimal/objeto).
 *   - Pila de valores + marcos con locales en slots (sin diccionarios en el
 *     camino caliente) y upvalues por celda (closures de verdad).
 *   - Despacho con "computed goto" (GCC): un salto indirecto por instrucción.
 *   - Recolector de basura mark-and-sweep para listas, textos, closures y celdas.
 *   - Las constantes enteras y las comparaciones tienen caminos rápidos.
 *
 * Semántica: espejo del intérprete de referencia (jp/interprete.py):
 *   - `+` concatena si hay texto; `*` repite texto; división exacta queda entera.
 *   - `%` es el módulo de Python (piso), no el de C (truncado).
 *   - Solo `nulo` y `falso` son falsos: el 0 es verdadero.
 *   - `1 == verdadero` es falso; `1 == 1.0` es verdadero.
 *   - `muestra`/`imprime` imprimen con jp_a_texto, separados por espacio.
 *   - `para x en 5` itera 1..5; los rangos `a..b` son inclusivos y al revés.
 *
 * Formato .jpb (little-endian):
 *   "JPB1" u32 version u32 n_funciones u32 n_cadenas u32 n_globales u32 reservado
 *   cadenas:  n_cadenas × (u32 largo, bytes UTF-8)
 *   globales: n_globales × u32 índice de cadena
 *   funciones: por cada una
 *       u32 nombre_idx, u32 aridad, u32 n_slots
 *       n_slots × u8 (1 = el slot guarda una celda)
 *       u32 n_upvalues × (u8 es_local, u32 índice)
 *       u32 n_const_i × i64
 *       u32 n_const_d × f64
 *       u32 n_const_s × u32 índice de cadena
 *       u32 n_codigo × bytes
 *       u32 n_lineas × (u32 pc, u32 linea)
 *   u32 n_fuente × bytes (código fuente, para los errores)
 *
 * Uso:
 *   jpvm programa.jpb            ejecuta un bytecode compilado
 *   jpvm --info programa.jpb     muestra cabecera y funciones
 *   jpvm --dumplineas ...        diagnóstico
 *
 * Compilar:  make -C motor-c
 * ==========================================================================*/

#define _POSIX_C_SOURCE 200809L

#define _DEFAULT_SOURCE 1
#include <ctype.h>
#include <errno.h>
#include <dirent.h>
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <sys/mman.h>

/* Frontend en C: permite ejecutar un .jp directamente (jpvm programa.jp). */
#include "compilar.h"
#include <unistd.h>

/* API pública del runtime embebible. */
#include "../include/jp.h"

/* FFI (F3): bibliotecas compartidas del sistema, para el bloque `externo`. */
#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

/* ---------------------------------------------------------------- valores */

typedef enum { T_NULO = 0, T_BOOL, T_INT, T_DBL, T_OBJ } Etiqueta;

typedef struct Obj Obj;
typedef struct {
    uint8_t etiqueta;
    union {
        int64_t entero;
        double decimal;
        Obj *obj;
    } v;
} Valor;

typedef enum {
    O_TEXTO = 1, O_LISTA, O_FUNCION, O_NATIVA, O_CELDA, O_ITER, O_DICTO, O_LIGADA,
    O_CLASE, O_INSTANCIA, O_METODO, O_PUNTERO, O_ANFITRION, O_GENERADOR, O_TAREA, O_CANAL
} TipoObj;

struct Obj {
    uint8_t tipo;
    uint8_t marcado;
    uint8_t generacion; /* F8 paso 4: 0 = joven (nursery), 1 = viejo (promovido) */
    uint8_t recordado;  /* F8 paso 4: está en el conjunto recordado del GC */
    Obj *siguiente;
};

typedef struct {
    Obj cabecera;
    uint32_t largo;
    uint32_t hash;
    char *datos; /* NUL terminado, para interpolar con C */
} Texto;

typedef struct {
    Obj cabecera;
    uint32_t largo;
    uint32_t capacidad;
    Valor *elementos;
} Lista;

typedef struct {
    uint8_t es_local; /* 1 = slot del marco que la crea, 0 = upvalue del padre */
    uint32_t indice;
} DescUpvalue;

typedef struct Funcion {
    uint32_t indice;
    Texto *nombre;
    uint32_t aridad;
    uint32_t modulo;         /* módulo (archivo) que define la función */
    uint32_t gbase;          /* base de sus globales en la tabla única */
    uint32_t n_slots;
    uint8_t *flags_celda;
    uint32_t n_upvalues;
    DescUpvalue *upvalues;
    uint32_t n_const_i, n_const_d, n_const_s;
    int es_generador; /* 1 si la función contiene 'cede' */
    int64_t *const_i;
    double *const_d;
    Texto **const_s;
    uint32_t *codigo;
    uint32_t largo_codigo;
    uint32_t n_lineas;
    uint32_t *lineas; /* pares (pc, linea) */
    void *nativo;    /* código AOT (F8 paso 3) o NULL */
    int nativo_flotante; /* 1 = nativo en modo flotante (F8 paso 3b) */
} Funcion;

typedef struct {
    Obj cabecera;
    Funcion *funcion;
    uint32_t n_upvalues;
    Obj **upvalues; /* celdas */
} Cierre;

typedef struct JP_VM VM;

typedef Valor (*NativaPtr)(VM *vm, int argc, Valor *args);

typedef struct {
    Obj cabecera;
    const char *nombre;
    int8_t aridad; /* -1 = varargs */
    NativaPtr funcion;
} Nativa;

/* Función C registrada por el anfitrión (API pública). */
typedef struct {
    Obj cabecera;
    char *nombre;
    JP_HostFunction funcion;
    void *contexto;
    void (*finalizador)(void *);
    int activo;
} Anfitrion;

/* Registro persistente de funciones anfitrionas: sobrevive a jp_vm_reset y
 * permite volver a instalarlas cuando se carga un programa nuevo. */
typedef struct {
    char *nombre;
    JP_HostFunction funcion;
    void *contexto;
    void (*finalizador)(void *);
    int activo;
} RegistroAnfitrion;

/* Callback C → JP: wrapper que llama a una función JP desde C. */
typedef struct {
    Obj cabecera;
    char *nombre_jp;           /* nombre de la función JP */
    JP_CallbackFunction callback; /* wrapper C genérico */
    void *userdata;
    void (*finalizador)(void *);
    JP_VM *vm;                 /* VM propietaria */
    int activo;
} CallbackJP;

/* Registro persistente de callbacks: sobrevive a jp_vm_reset. */
typedef struct {
    char *nombre_jp;
    JP_CallbackFunction callback;
    void *userdata;
    void (*finalizador)(void *);
    int activo;
} RegistroCallback;

#define BIBLIOTECAS_MAX 32
#define ARGS_EXTERNOS_MAX 6
#define CALLBACKS_MAX 32

typedef struct {
    char nombre[128];
    void *manejador;
} BibliotecaFFI;

typedef struct {
    Obj cabecera;
    Valor valor;
} Celda;

/* Diccionario: claves de texto, en orden de inserción (como Python) y con
 * una tabla hash de índices para que buscar sea O(1). */
typedef struct {
    Texto *clave;
    Valor valor;
} EntradaDict;

typedef struct {
    Obj cabecera;
    uint32_t largo;             /* entradas usadas, en orden de inserción */
    uint32_t capacidad;
    EntradaDict *entradas;
    uint32_t capacidad_indice;  /* potencia de dos */
    uint32_t *indice;           /* ranura -> (índice de entrada + 1); 0 = libre */
} Dicto;

typedef struct {
    Obj cabecera;
    Lista *lista;
    uint32_t indice;
    Dicto *dicto;      /* si el iterable era un dict, para (clave, valor) */
    struct Generador *gen; /* si el iterable es un generador (perezoso) */
} Iter;

/* Nativa ligada a un receptor: "hola".mayusculas  (sin llamar todavía). */
typedef struct {
    Obj cabecera;
    Texto *nombre;
    Valor receptor;
} Ligada;

/* Una clase de JP (v1.25): molde con métodos y madre, como ClaseJP. */
typedef struct {
    Obj cabecera;
    Texto *nombre;
    Valor padre;              /* la clase madre (O_CLASE) o nulo */
    uint32_t n_metodos;
    Texto **nombres_met;
    Cierre **metodos;
} Clase;

/* Un objeto de una clase: sus campos viven en un diccionario. */
typedef struct {
    Obj cabecera;
    Clase *clase;
    Dicto *campos;
} Instancia;

/* Puntero opaco del FFI: una dirección de C que JP puede guardar, pasar y
 * comparar, pero nunca desreferenciar sola. */
typedef struct {
    Obj cabecera;
    void *direccion;
} Puntero;

/* Generador: función suspendida que produce valores uno a uno.
 * Se crea con 'generar f(args)' (OP_GEN_CREAR) y corre al reanudarlo con
 * 'siguiente(g)' o con 'para v en g'. Al suspender (OP_PRODUCIR) copia sus
 * slots y operandos a su propio buffer: la pila global es del llamador. */
#define GEN_PILA_MAX 1024
#define GEN_MANEJAS_MAX 16
/* Un 'intenta' del generador, guardado mientras está suspendida: marco y sp
 * relativos a su propio marco base (la región se reinstala entera). */
typedef struct {
    int32_t diff_marco;   /* m->marco - marco del generador */
    uint32_t offset_sp;   /* m->sp - base del marco del generador */
    uint32_t pc;
} ManejaGen;

typedef struct Marco {
    Funcion *funcion;
    Valor *base;      /* primer local */
    uint32_t *ip;
    Obj **upvalues;
    uint32_t n_upvalues;
    uint32_t n_manejadores;  /* 'intenta' activos al entrar al marco */
    uint32_t n_args;         /* argumentos pasados (sin rellenar defectos) */
} Marco;

typedef struct Generador {
    Obj cabecera;
    Funcion *funcion;       /* función generadora */
    Cierre *cierre;         /* sus upvalues */
    uint32_t *ip_guardado;  /* IP donde se suspendió (NULL si no ha arrancado) */
    Marco marco_guardado;   /* su marco base al suspender (copia) */
    Valor pila[GEN_PILA_MAX]; /* slots + operandos al suspender (o los args) */
    uint32_t n_pila;
    uint32_t n_args;        /* argumentos de 'generar f(...)' */
    int estado;             /* 0=suspendido, 1=corriendo, 2=terminado, 3=nuevo */
    int tiene_valor;        /* 1 = la reanudación cedió un valor */
    ManejaGen manejadores[GEN_MANEJAS_MAX]; /* 'intenta' activos al suspender */
    uint32_t n_manejadores_guardados;
    Valor ultimo_valor;     /* último valor cedido */
    JP_VM *vm;
} Generador;

/* Tarea: función ejecutándose en un hilo del SO. */
typedef struct {
    Obj cabecera;
    pthread_t hilo;
    int terminada;
    Valor resultado;
    int tiene_resultado;
    JP_VM *vm;
    Funcion *funcion;
} Tarea;

/* Canal: cola thread-safe para comunicación entre tareas. */
typedef struct {
    Obj cabecera;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    Valor *buffer;
    uint32_t capacidad;
    uint32_t frente;
    uint32_t fondo;
    uint32_t count;
    int cerrado;
    JP_VM *vm;
} Canal;

/* Un método ya ligado a su objeto: punto.mover (sin llamar todavía). */
typedef struct {
    Obj cabecera;
    Cierre *cierre;
    Valor receptor;
} Metodo;

/* Un 'intenta' activo: a dónde volver si algo falla dentro. */
typedef struct {
    Marco *marco;
    Valor *sp;
    uint32_t pc;      /* palabra del bytecode donde empieza el 'atrapa' */
} Maneja;

/* Un bucle en curso (el del programa o el de una nativa que llama a JP).
 * 'piso' es el marco por debajo del cual este nivel ya no puede atrapar: si el
 * 'intenta' que falla vive más arriba, el error sigue hacia fuera (y la pila
 * de C de la nativa se descarta, como en Python al desenrollar). */
typedef struct {
    jmp_buf salto;
    Marco *piso;
} Nivel;

/* ---------------------------------------------------------------- la VM */

#define PILA_MAX 65536
#define MARCOS_MAX 4096
#define GLOBALES_MAX 4096

typedef struct {
    Texto *nombre;
    Valor valor;
    uint8_t definido;
} Global;

static int textos_iguales(Texto *a, Texto *b);

/* Registro de nativas por nombre: es lo que hace posible los métodos de
 * valor ("hola".mayusculas() y tambien lista.agregar como función suelta).
 * Vive dentro de cada VM: dos runtimes no comparten registro. */
#define NATIVAS_MAX 128

/* Un archivo dentro del mismo programa: su función principal, dónde
 * empiezan sus globales en la tabla concatenada, qué nombres exporta y su
 * fuente (para mostrar sus errores). El diccionario exportado se crea la
 * primera vez que alguien lo importa y se reutiliza después. */
typedef struct {
    uint32_t funcion;        /* función principal del módulo */
    uint32_t gbase;          /* base de sus globales */
    uint32_t n_exp;          /* nombres que exporta */
    Texto **exp_nombres;
    uint32_t *exp_gidx;      /* índice global local a su módulo */
    Valor cache;             /* diccionario exportado (al ejecutarlo) */
    int ejecutado;
    char *fuente;
    uint32_t largo_fuente;
} ModuloC;

struct JP_VM {
    ModuloC *modulos;
    uint32_t n_modulos;
    Valor pila[PILA_MAX];
    Valor *sp;
    Marco marcos[MARCOS_MAX];
    Marco *marco;
    Global *globales;       /* compartible entre VMs (hilos, servidor) */
    uint32_t n_globales;
    jmp_buf salto_error;
    Nivel niveles[256];     /* un nivel por cada bucle en curso (programa y nativas) */
    uint32_t n_niveles;
    char error[512];
    uint32_t linea_error;
    Marco *piso_marco;     /* el bucle vuelve cuando un 'retorna' baja hasta aquí */
    Maneja manejadores[64];
    uint32_t n_manejadores;
    uint32_t pc_inicio;    /* pc desde el que (re)arranca el bucle tras atrapar */
    Valor ultimo_valor;
    Generador *gen_actual; /* el generador que corre OP_PRODUCIR ahora */
    Lista *iter_nulo;
    /* cadenas del programa (no son basura) */
    Texto **cadenas;
    uint32_t n_cadenas;
    Funcion *funciones;
    uint32_t n_funciones;
    char *fuente;
    uint32_t largo_fuente;
    Obj *objetos;        /* objetos jóvenes (nursery) para el GC */
    Obj *objetos_viejos; /* F8 paso 4: objetos promovidos del GC generacional */
    size_t bytes_reservados;
    size_t umbral_gc;
    size_t bytes_jovenes;      /* F8 paso 4: bytes sin promover */
    size_t umbral_joven;       /* F8 paso 4: umbral de recolección menor */
    Obj **recordados;          /* F8 paso 4: conjunto recordado */
    uint32_t n_recordados, cap_recordados;
    int nativos_instalados;

    /* Código AOT compilado al cargar el blob (una página RWX compartida). */
    uint8_t *codigo_aot;
    size_t largo_aot;

    /* Registro de nativas de ESTA VM (no es global). */
    Nativa *nativas_por_nombre[NATIVAS_MAX];
    const char *nombres_nativas[NATIVAS_MAX];
    uint32_t n_nativas_registradas;

    /* Programa cargado y argumentos de `argumentos()`. */
    Funcion *funciones_deblob;
    uint32_t total_funciones;
    int n_args_programa;
    char **args_programa;

    /* Bibliotecas FFI abiertas por ESTA VM. */
    BibliotecaFFI bibliotecas_ffi[BIBLIOTECAS_MAX];
    int n_bibliotecas_ffi;

    /* Centinela de argumentos ausentes, por VM para no compartir estado
     * mutable entre instancias. */
    Obj centinela_defecto;

    /* PRNG propio: rand() es estado global de la libc y rompería el
     * aislamiento entre VMs. */
    uint64_t semilla;

    /* Handles vivos que el anfitrión mantiene como raíces del GC. */
    JP_Value *manejadores_valor;

    /* Funciones C registradas por el anfitrión. */
    RegistroAnfitrion *anfitriones;
    uint32_t n_anfitriones;
    uint32_t capacidad_anfitriones;

    /* Callbacks C → JP registrados. */
    RegistroCallback *callbacks;
    uint32_t n_callbacks;
    uint32_t capacidad_callbacks;

    /* Afinidad de hilo y recuperación de errores de la API. */
    uintptr_t hilo_dueno;
    int salto_armado;
    int error_activo;
    JP_Status ultimo_status;
};

/* Mutex global (GIL) para proteger el estado de la VM entre hilos. */
static pthread_mutex_t vm_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Cerrojo de ejecución (el "GIL" de JP): sólo un hilo ejecuta bytecode a la
 * vez. Se toma por lotes: el bucle lo cede cada PASOS_LOTE instrucciones y
 * las nativas que bloquean (canales, esperar, joins, HTTP) lo sueltan
 * mientras aguardan, para que las tareas cooperen de verdad. */
static pthread_mutex_t run_mutex = PTHREAD_MUTEX_INITIALIZER;
static __thread int posee_run = 0;
#define PASOS_LOTE 1000
static void run_tomar(void) { if (!posee_run) { pthread_mutex_lock(&run_mutex); posee_run = 1; } }
static void run_soltar(void) { if (posee_run) { pthread_mutex_unlock(&run_mutex); posee_run = 0; } }
static void run_ceder(void) { if (posee_run) { pthread_mutex_unlock(&run_mutex); pthread_mutex_lock(&run_mutex); } }

/* La VM "actual" es sólo un puntero de enrutado por hilo. Todo el estado
 * mutable vive en la instancia; las funciones internas lo usan para no
 * tener que pasar el contexto por 200 firmas. */
struct JP_Value {
    JP_VM *vm;
    Valor valor;
    JP_Value *siguiente;
};

static _Thread_local VM *vm = NULL;

/* Pilas TLS de recovery de errores de la API pública. El runtime JP sigue
 * usando sus propios niveles; esto captura lo que escapa por encima. */
static _Thread_local jmp_buf jp_salto_stack[64];
static _Thread_local int jp_salto_cantidad = 0;

/* Registro de nativas por nombre de la VM actual. */
static Nativa *nativa_por_nombre(Texto *nombre) {
    for (uint32_t i = 0; i < vm->n_nativas_registradas; i++) {
        Nativa *n = vm->nativas_por_nombre[i];
        if (n && n->nombre && strlen(n->nombre) == nombre->largo &&
            memcmp(n->nombre, nombre->datos, nombre->largo) == 0) {
            return n;
        }
    }
    return NULL;
}

/* Salto hacia la recuperación activa: el marco de la API pública si lo hay,
 * si no el del proceso (CLI). Nunca se salta el marco del host. */
static void jp_saltar_error(JP_VM *v) {
    if (jp_salto_cantidad > 0) longjmp(jp_salto_stack[jp_salto_cantidad - 1], 1);
    if (v && v->salto_armado) longjmp(v->salto_error, 1);
    if (v) { fprintf(stderr, "jpvm: %s\n", v->error); exit(70); }
    fprintf(stderr, "jpvm: error\n");
    exit(70);
}

/* ----------------------------------------------------------- utilidades */

/* PRNG propio por VM: el `rand()` de la libc es estado global y rompería el
 * aislamiento entre instancias. */
static uint64_t siguiente_aleatorio(VM *v) {
    uint64_t x = v->semilla ? v->semilla : 0x9E3779B97F4A7C15ULL;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    v->semilla = x;
    return x;
}

static JP_Value *handle_nuevo(JP_VM *v, Valor valor) {
    JP_Value *h = (JP_Value *)malloc(sizeof(JP_Value));
    if (!h) {
        snprintf(v->error, sizeof(v->error), "sin memoria para un valor de host");
        v->linea_error = 0;
        v->error_activo = 1;
        v->ultimo_status = JP_ERROR_MEMORY;
        jp_saltar_error(v);
    }
    h->vm = v;
    h->valor = valor;
    h->siguiente = v->manejadores_valor;
    v->manejadores_valor = h;
    return h;
}

static void handle_liberar(JP_VM *v, JP_Value *h) {
    if (!h) return;
    JP_Value **enlace = &v->manejadores_valor;
    while (*enlace) {
        if (*enlace == h) { *enlace = h->siguiente; break; }
        enlace = &(*enlace)->siguiente;
    }
    free(h);
}

static void *memoria(size_t bytes) {
    void *p = malloc(bytes ? bytes : 1);
    if (!p) {
        if (vm) {
            snprintf(vm->error, sizeof(vm->error), "sin memoria para ejecutar");
            vm->linea_error = 0;
            vm->error_activo = 1;
            vm->ultimo_status = JP_ERROR_MEMORY;
            if (jp_salto_cantidad > 0) longjmp(jp_salto_stack[jp_salto_cantidad - 1], 1);
            if (vm->salto_armado) longjmp(vm->salto_error, 1);
        }
        fprintf(stderr, "jpvm: sin memoria\n");
        exit(70);
    }
    return p;
}

static uint32_t leer_u32(const uint8_t *b) {
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
           ((uint32_t)b[3] << 24);
}

static uint64_t leer_u64(const uint8_t *b) {
    uint64_t x = 0;
    for (int i = 7; i >= 0; i--) x = (x << 8) | b[i];
    return x;
}

static void error_en(int linea, const char *formato, ...) {
    va_list ap;
    va_start(ap, formato);
    vsnprintf(vm->error, sizeof(vm->error), formato, ap);
    va_end(ap);
    vm->linea_error = (uint32_t)linea;
    vm->error_activo = 1;
    vm->ultimo_status = JP_ERROR_RUNTIME;
    if (vm->n_manejadores > 0 && vm->n_niveles > 0)
        longjmp(vm->niveles[vm->n_niveles - 1].salto, 1);
    if (jp_salto_cantidad > 0) longjmp(jp_salto_stack[jp_salto_cantidad - 1], 1);
    if (!vm->salto_armado) {
        fprintf(stderr, "jpvm: %s\n", vm->error);
        exit(70);
    }
    jp_saltar_error(vm);
}

/* ------------------------------------------------------------- objetos */

static void *nuevo_objeto(size_t bytes, uint8_t tipo) {
    Obj *obj = memoria(bytes);
    memset(obj, 0, bytes);
    obj->tipo = tipo;
    obj->generacion = 0; /* todo objeto nace joven (F8 paso 4) */
    obj->siguiente = vm->objetos;
    vm->objetos = obj;
    vm->bytes_reservados += bytes;
    vm->bytes_jovenes += bytes;
    return obj;
}

/* Barrera de escritura del GC generacional (F8 paso 4): toda escritura de un
 * valor en un objeto que puede ser viejo la anota en el conjunto recordado,
 * para que la recolección menor encuentre sus hijos jóvenes. */
static void barrera_escritura(Obj *contenedor) {
    if (!contenedor || contenedor->generacion != 1 || contenedor->recordado) return;
    if (vm->n_recordados == vm->cap_recordados) {
        uint32_t cap = vm->cap_recordados ? vm->cap_recordados * 2 : 64;
        Obj **nuevos = (Obj **)realloc(vm->recordados, cap * sizeof(Obj *));
        if (!nuevos) return;
        vm->recordados = nuevos;
        vm->cap_recordados = cap;
    }
    contenedor->recordado = 1;
    vm->recordados[vm->n_recordados++] = contenedor;
}

static void quizas_recolectar(void); /* adelante: definido con el GC */

static Texto *nuevo_texto_largo(const char *datos, uint32_t largo) {
    /* F8 paso 5: el texto es la asignación más común, así que aquí también
     * se revisa el umbral (antes solo L_LISTA/L_RANGO/L_DICT lo hacían).
     * Los sitios que construyen un objeto por partes lo apoyan en la pila
     * para que sobreviva a esta recolección. */
    quizas_recolectar();
    Texto *t = nuevo_objeto(sizeof(Texto), O_TEXTO);
    t->largo = largo;
    t->datos = memoria(largo + 1);
    if (datos) memcpy(t->datos, datos, largo);
    t->datos[largo] = '\0';
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < largo; i++) {
        h ^= (unsigned char)t->datos[i];
        h *= 16777619u;
    }
    t->hash = h;
    return t;
}

static Texto *nuevo_texto(const char *datos) {
    return nuevo_texto_largo(datos, datos ? (uint32_t)strlen(datos) : 0);
}

/* ---------------------------------------------------------------- UTF-8
 * JP es un lenguaje en español: "Maturín" tiene 7 letras, no 8. El texto se
 * guarda en bytes (UTF-8), pero longitud/letra/subtexto/invertir y compañía
 * cuentan CARACTERES, igual que el motor de Python. */

static uint32_t utf8_ancho(unsigned char primero) {
    if (primero < 0x80) return 1;
    if ((primero & 0xE0) == 0xC0) return 2;
    if ((primero & 0xF0) == 0xE0) return 3;
    if ((primero & 0xF8) == 0xF0) return 4;
    return 1; /* byte suelto: se trata como un carácter para no perder nada */
}

/* Cuántos caracteres hay en estos bytes. */
static uint32_t utf8_largo(const char *datos, uint32_t bytes) {
    uint32_t i = 0, n = 0;
    while (i < bytes) { i += utf8_ancho((unsigned char)datos[i]); n++; }
    return n;
}

/* El byte donde empieza el carácter número `caracter` (bytes si se pasa). */
static uint32_t utf8_byte_de(const char *datos, uint32_t bytes, uint32_t caracter) {
    uint32_t i = 0, n = 0;
    while (i < bytes && n < caracter) { i += utf8_ancho((unsigned char)datos[i]); n++; }
    return i;
}

/* Cuántos caracteres hay antes de este byte (para devolver posiciones). */
static uint32_t utf8_caracter_de(const char *datos, uint32_t byte) {
    uint32_t i = 0, n = 0;
    while (i < byte) { i += utf8_ancho((unsigned char)datos[i]); n++; }
    return n;
}

static Lista *nueva_lista(uint32_t capacidad) {
    Lista *l = nuevo_objeto(sizeof(Lista), O_LISTA);
    l->largo = 0;
    l->capacidad = capacidad ? capacidad : 4;
    l->elementos = memoria(sizeof(Valor) * l->capacidad);
    return l;
}

static void lista_asegurar(Lista *l, uint32_t necesarios) {
    if (necesarios <= l->capacidad) return;
    while (l->capacidad < necesarios) l->capacidad *= 2;
    Valor *nuevos = memoria(sizeof(Valor) * l->capacidad);
    memcpy(nuevos, l->elementos, sizeof(Valor) * l->largo);
    free(l->elementos);
    l->elementos = nuevos;
}

static void lista_agregar(Lista *l, Valor v) {
    lista_asegurar(l, l->largo + 1);
    barrera_escritura((Obj *)l);
    l->elementos[l->largo++] = v;
}

static Dicto *nuevo_dicto(void) {
    Dicto *d = nuevo_objeto(sizeof(Dicto), O_DICTO);
    d->capacidad = 4;
    d->entradas = memoria(sizeof(EntradaDict) * d->capacidad);
    d->capacidad_indice = 8;
    d->indice = memoria(sizeof(uint32_t) * d->capacidad_indice);
    memset(d->indice, 0, sizeof(uint32_t) * d->capacidad_indice);
    return d;
}

static uint32_t dicto_ranura(Dicto *d, Texto *clave) {
    uint32_t mascara = d->capacidad_indice - 1;
    uint32_t i = clave->hash & mascara;
    while (d->indice[i] != 0) {
        if (textos_iguales(d->entradas[d->indice[i] - 1].clave, clave)) return i;
        i = (i + 1) & mascara;
    }
    return i;
}

static Valor *dicto_buscar(Dicto *d, Texto *clave) {
    uint32_t ranura = dicto_ranura(d, clave);
    if (d->indice[ranura] == 0) return NULL;
    return &d->entradas[d->indice[ranura] - 1].valor;
}

static void dicto_reindexar(Dicto *d, uint32_t nueva_capacidad) {
    free(d->indice);
    d->capacidad_indice = nueva_capacidad;
    d->indice = memoria(sizeof(uint32_t) * nueva_capacidad);
    memset(d->indice, 0, sizeof(uint32_t) * nueva_capacidad);
    for (uint32_t k = 0; k < d->largo; k++)
        d->indice[dicto_ranura(d, d->entradas[k].clave)] = k + 1;
}

static void dicto_poner(Dicto *d, Texto *clave, Valor valor) {
    uint32_t ranura = dicto_ranura(d, clave);
    if (d->indice[ranura] != 0) {
        barrera_escritura((Obj *)d);
        d->entradas[d->indice[ranura] - 1].valor = valor;
        return;
    }
    if (d->largo == d->capacidad) {
        d->capacidad *= 2;
        d->entradas = realloc(d->entradas, sizeof(EntradaDict) * d->capacidad);
    }
    barrera_escritura((Obj *)d);
    d->entradas[d->largo].clave = clave;
    d->entradas[d->largo].valor = valor;
    d->largo += 1;
    if (d->largo * 4 > d->capacidad_indice * 3) dicto_reindexar(d, d->capacidad_indice * 2);
    else d->indice[ranura] = d->largo;
}

static Valor de_objeto(Obj *obj);

/* ---------------- Métodos de valor ("hola".mayusculas(), [1].agregar(x)) ------
 * Son las mismas nativas, con el receptor como primer argumento; la tabla de
 * cada tipo decide qué nombres existen (como en el motor de Python). */

static const char *const METODOS_TEXTO[] = {
    "mayusculas", "minusculas", "recortar", "separar", "reemplazar", "subtexto",
    "letra", "contiene", "longitud", "empezar_con", "terminar_con", "buscar",
    "repetir", "invertir", "indice_de",
};
static const char *const METODOS_LISTA[] = {
    "agregar", "longitud", "contiene", "mapear", "filtrar", "reducir", "para_cada",
    "ordenar", "invertir", "sumar", "indice_de", "insertar", "quitar", "eliminar",
    "unir",
};
static const char *const METODOS_DICTO[] = {"claves", "tiene", "valores", "elementos"};
#define N_METODOS(tabla) (sizeof(tabla) / sizeof((tabla)[0]))

static int nombre_en_tabla(const char *const *tabla, size_t n, Texto *nombre) {
    for (size_t i = 0; i < n; i++) {
        size_t largo = strlen(tabla[i]);
        if (largo == nombre->largo && memcmp(tabla[i], nombre->datos, largo) == 0) return 1;
    }
    return 0;
}

/* Devuelve la nativa que implementa `nombre` para el receptor, o NULL. */
static Nativa *metodo_de_valor(Valor receptor, Texto *nombre) {
    if (receptor.etiqueta != T_OBJ) return NULL;
    const char *const *tabla = NULL;
    size_t n = 0;
    switch (receptor.v.obj->tipo) {
        case O_TEXTO: tabla = METODOS_TEXTO; n = N_METODOS(METODOS_TEXTO); break;
        case O_LISTA: tabla = METODOS_LISTA; n = N_METODOS(METODOS_LISTA); break;
        case O_DICTO: tabla = METODOS_DICTO; n = N_METODOS(METODOS_DICTO); break;
        default: return NULL;
    }
    if (!nombre_en_tabla(tabla, n, nombre)) return NULL;
    return nativa_por_nombre(nombre);
}

static Valor de_ligada(Nativa *nativa, Valor receptor) {
    *vm->sp++ = receptor; /* apoyado en la pila: raíz del GC */
    Texto *nombre = nuevo_texto_largo(nativa->nombre, (uint32_t)strlen(nativa->nombre));
    vm->sp--;
    Ligada *lig = nuevo_objeto(sizeof(Ligada), O_LIGADA);
    lig->nombre = nombre;
    lig->receptor = receptor;
    return de_objeto((Obj *)lig);
}

static Celda *nueva_celda(Valor v) {
    Celda *c = nuevo_objeto(sizeof(Celda), O_CELDA);
    c->valor = v;
    return c;
}

/* ------------------------------------------------------- constructores */

static Valor de_nulo(void) { Valor v; v.etiqueta = T_NULO; v.v.entero = 0; return v; }
static Valor de_bool(int b) { Valor v; v.etiqueta = T_BOOL; v.v.entero = b ? 1 : 0; return v; }
static Valor de_entero(int64_t i) { Valor v; v.etiqueta = T_INT; v.v.entero = i; return v; }
static Valor de_decimal(double d) { Valor v; v.etiqueta = T_DBL; v.v.decimal = d; return v; }
static Valor de_objeto(Obj *o) { Valor v; v.etiqueta = T_OBJ; v.v.obj = o; return v; }

/* Centinela de "este argumento no vino": la llamada rellena con él los
 * parámetros que faltan y el prólogo DEFECTOS de la función lo sustituye
 * por el valor por defecto. Nunca se ve desde JP. */
static Obj centinela_defecto = { 250, 1, 0, 0, NULL };
static Valor de_centinela(void) { return de_objeto(&centinela_defecto); }
static int es_sin_valor(Valor v) {
    return v.etiqueta == T_OBJ && v.v.obj == &centinela_defecto;
}
static Valor de_texto(Texto *t) { return de_objeto((Obj *)t); }
static Valor de_lista(Lista *l) { return de_objeto((Obj *)l); }

static int es_verdad(Valor v) {
    if (v.etiqueta == T_NULO) return 0;
    if (v.etiqueta == T_BOOL) return v.v.entero != 0;
    return 1; /* el 0 es verdadero, como en Ruby */
}

static int es_numero(Valor v) { return v.etiqueta == T_INT || v.etiqueta == T_DBL; }

/* ------------------------------------------------------- texto de JP */

/* Reproduce str(float) de Python (el más corto que vuelve exacto). */
static void decimal_a_texto(double d, char *salida, size_t tamano) {
    if (isnan(d)) { snprintf(salida, tamano, "nan"); return; }
    if (isinf(d)) { snprintf(salida, tamano, d > 0 ? "inf" : "-inf"); return; }
    if (d == floor(d) && fabs(d) < 1e16) {
        snprintf(salida, tamano, "%.0f", d);
        return;
    }
    for (int precision = 1; precision <= 17; precision++) {
        snprintf(salida, tamano, "%.*g", precision, d);
        if (strtod(salida, NULL) == d) return;
    }
}

static void texto_de(Valor v, char *salida, size_t tamano);
static Valor llamar_valor(Valor callee, int argc, Valor *args);  /* reentra al bucle */

static void texto_inspeccion(Valor v, char *salida, size_t tamano) {
    if (v.etiqueta == T_OBJ && v.v.obj->tipo == O_TEXTO) {
        Texto *t = (Texto *)v.v.obj;
        snprintf(salida, tamano, "\"%.*s\"", (int)t->largo, t->datos);
        return;
    }
    texto_de(v, salida, tamano);
}

static void texto_de(Valor v, char *salida, size_t tamano) {
    switch (v.etiqueta) {
        case T_NULO:
            snprintf(salida, tamano, "nulo");
            return;
        case T_BOOL:
            snprintf(salida, tamano, v.v.entero ? "verdadero" : "falso");
            return;
        case T_INT:
            snprintf(salida, tamano, "%lld", (long long)v.v.entero);
            return;
        case T_DBL: {
            double d = v.v.decimal;
            if (d == floor(d) && fabs(d) < 1e18) {
                snprintf(salida, tamano, "%.0f", d);
                return;
            }
            decimal_a_texto(d, salida, tamano);
            return;
        }
        case T_OBJ:
            break;
    }
    Obj *obj = v.v.obj;
    switch (obj->tipo) {
        case O_TEXTO: {
            Texto *t = (Texto *)obj;
            size_t copiar = t->largo < tamano - 1 ? t->largo : tamano - 1;
            memcpy(salida, t->datos, copiar);
            salida[copiar] = '\0';
            return;
        }
        case O_LISTA: {
            Lista *l = (Lista *)obj;
            size_t usado = 0;
            usado += (size_t)snprintf(salida + usado, tamano - usado, "[");
            for (uint32_t i = 0; i < l->largo && usado < tamano; i++) {
                char trozo[1024];
                texto_inspeccion(l->elementos[i], trozo, sizeof(trozo));
                usado += (size_t)snprintf(salida + usado, tamano - usado, "%s%s",
                                          i ? ", " : "", trozo);
            }
            snprintf(salida + usado, tamano - usado, "]");
            return;
        }
        case O_DICTO: {
            Dicto *d = (Dicto *)obj;
            size_t usado = 0;
            usado += (size_t)snprintf(salida + usado, tamano - usado, "{");
            for (uint32_t i = 0; i < d->largo && usado < tamano; i++) {
                char clave[512], valor[1024];
                snprintf(clave, sizeof(clave), "\"%.*s\"", (int)d->entradas[i].clave->largo,
                         d->entradas[i].clave->datos);
                texto_inspeccion(d->entradas[i].valor, valor, sizeof(valor));
                usado += (size_t)snprintf(salida + usado, tamano - usado, "%s%s: %s",
                                          i ? ", " : "", clave, valor);
            }
            snprintf(salida + usado, tamano - usado, "}");
            return;
        }
        case O_FUNCION:
            snprintf(salida, tamano, "<fun %.*s>",
                     (int)((Cierre *)obj)->funcion->nombre->largo,
                     ((Cierre *)obj)->funcion->nombre->datos);
            return;
        case O_NATIVA:
            snprintf(salida, tamano, "<nativa %s>", ((Nativa *)obj)->nombre);
            return;
        case O_PUNTERO:
            snprintf(salida, tamano, "<puntero 0x%llx>",
                     (unsigned long long)(uintptr_t)((Puntero *)obj)->direccion);
            return;
        case O_CLASE:
            snprintf(salida, tamano, "<clase %.*s>",
                     (int)((Clase *)obj)->nombre->largo, ((Clase *)obj)->nombre->datos);
            return;
        case O_METODO:
            snprintf(salida, tamano, "<método %.*s>",
                     (int)((Metodo *)obj)->cierre->funcion->nombre->largo,
                     ((Metodo *)obj)->cierre->funcion->nombre->datos);
            return;
        case O_INSTANCIA: {
            Instancia *ins = (Instancia *)obj;
            Dicto *d = ins->campos;
            size_t usado = 0;
            usado += (size_t)snprintf(salida + usado, tamano - usado, "%.*s{",
                                      (int)ins->clase->nombre->largo, ins->clase->nombre->datos);
            for (uint32_t i = 0; i < d->largo && usado < tamano; i++) {
                char valor[1024];
                texto_inspeccion(d->entradas[i].valor, valor, sizeof(valor));
                usado += (size_t)snprintf(salida + usado, tamano - usado, "%s%.*s: %s",
                                          i ? ", " : "", (int)d->entradas[i].clave->largo,
                                          d->entradas[i].clave->datos, valor);
            }
            snprintf(salida + usado, tamano - usado, "}");
            return;
        }
        default:
            snprintf(salida, tamano, "<objeto>");
            return;
    }
}

/* --------------------------------------------------------------- GC */

static void marcar(Valor v);
static void marcar_hijos(Obj *obj);
static void marcar_objeto(Obj *obj);

/* F8 paso 4: 1 durante la recolección menor. En ella los objetos viejos se
 * presumen vivos y no se recorren: sus hijos jóvenes se alcanzan por el
 * conjunto recordado. */
static int gc_menor;

/* F8 paso 2: caché inline de LLAMAR_DIRECTO, por índice de global. La
 * entrada guarda el cierre esperado y su función: si la global sigue
 * apuntando al mismo objeto, el camino rápido se salta toda la cadena de
 * despacho de LLAMAR. El cierre cacheado se marca como raíz en el GC, así
 * que su dirección no puede reciclarse y la comparación por puntero es
 * segura. */
static Obj *llamada_directo_obj[GLOBALES_MAX];
static Funcion *llamada_directo_fun[GLOBALES_MAX];

static void llamada_directo_limpiar(void) {
    memset(llamada_directo_obj, 0, sizeof llamada_directo_obj);
    memset(llamada_directo_fun, 0, sizeof llamada_directo_fun);
}

static void marcar_hijos(Obj *obj) {
    switch (obj->tipo) {
        case O_LISTA: {
            Lista *l = (Lista *)obj;
            for (uint32_t i = 0; i < l->largo; i++) marcar(l->elementos[i]);
            break;
        }
        case O_FUNCION: {
            Cierre *c = (Cierre *)obj;
            for (uint32_t i = 0; i < c->n_upvalues; i++) marcar_objeto(c->upvalues[i]);
            break;
        }
        case O_CELDA:
            marcar(((Celda *)obj)->valor);
            break;
        case O_ITER:
            if (((Iter *)obj)->lista) marcar_objeto((Obj *)((Iter *)obj)->lista);
            if (((Iter *)obj)->dicto) marcar_objeto((Obj *)((Iter *)obj)->dicto);
            if (((Iter *)obj)->gen) marcar_objeto((Obj *)((Iter *)obj)->gen);
            break;
        case O_GENERADOR: {
            Generador *g = (Generador *)obj;
            if (g->cierre) marcar_objeto((Obj *)g->cierre);
            marcar(g->ultimo_valor);
            for (uint32_t i = 0; i < g->n_pila; i++) marcar(g->pila[i]);
            break;
        }
        case O_DICTO: {
            Dicto *d = (Dicto *)obj;
            for (uint32_t i = 0; i < d->largo; i++) {
                marcar_objeto((Obj *)d->entradas[i].clave);
                marcar(d->entradas[i].valor);
            }
            break;
        }
        case O_LIGADA:
            marcar_objeto((Obj *)((Ligada *)obj)->nombre);
            marcar(((Ligada *)obj)->receptor);
            break;
        case O_CLASE: {
            Clase *c = (Clase *)obj;
            marcar_objeto((Obj *)c->nombre);
            marcar(c->padre);
            for (uint32_t i = 0; i < c->n_metodos; i++) {
                marcar_objeto((Obj *)c->nombres_met[i]);
                marcar_objeto((Obj *)c->metodos[i]);
            }
            break;
        }
        case O_INSTANCIA: {
            Instancia *ins = (Instancia *)obj;
            marcar_objeto((Obj *)ins->clase);
            marcar_objeto((Obj *)ins->campos);
            break;
        }
        case O_METODO: {
            Metodo *m = (Metodo *)obj;
            marcar_objeto((Obj *)m->cierre);
            marcar(m->receptor);
            break;
        }
        case O_TAREA: {
            Tarea *t = (Tarea *)obj;
            if (t->tiene_resultado) marcar(t->resultado);
            break;
        }
        case O_CANAL: {
            Canal *c = (Canal *)obj;
            for (uint32_t i = 0; i < c->count; i++)
                marcar(c->buffer[(c->frente + i) % c->capacidad]);
            break;
        }
        default:
            break;
    }
}

static void marcar_objeto(Obj *obj) {
    if (!obj || obj->marcado) return;
    if (gc_menor && obj->generacion == 1) return;
    obj->marcado = 1;
    marcar_hijos(obj);
}

static void marcar(Valor v) {
    if (v.etiqueta == T_OBJ) marcar_objeto(v.v.obj);
}

static void marcar_raices(void) {
    for (JP_Value *h = vm->manejadores_valor; h; h = h->siguiente) marcar(h->valor);
    for (Valor *p = vm->pila; p < vm->sp; p++) marcar(*p);
    /* las cadenas del programa (nombres de funciones/globales/constantes)
     * viven todo lo que vive la VM: sin marcarlas, el barrido las libera */
    for (uint32_t i = 0; i < vm->n_cadenas; i++) marcar_objeto((Obj *)vm->cadenas[i]);
    for (Marco *m = vm->marcos; m <= vm->marco; m++) {
        if (!m->funcion) continue;
        for (uint32_t i = 0; i < m->funcion->n_slots; i++) marcar(*(m->base + i));
        for (uint32_t i = 0; i < m->n_upvalues; i++) marcar_objeto(m->upvalues[i]);
    }
    for (uint32_t i = 0; i < vm->n_globales; i++) marcar(vm->globales[i].valor);
    /* la caché de LLAMAR_DIRECTO mantiene vivos los cierres que guarda */
    for (uint32_t i = 0; i < GLOBALES_MAX; i++)
        if (llamada_directo_obj[i]) marcar_objeto(llamada_directo_obj[i]);
    /* el registro de nativas es una raíz de por vida: al cargar el programa
     * el contador de globales se reinicia y las Nativa quedarían solo en
     * este array; sin marcarlas, el barrido las liberaba y cualquier
     * método de valor posterior leía memoria muerta (red-profunda) */
    for (uint32_t i = 0; i < vm->n_nativas_registradas; i++)
        if (vm->nativas_por_nombre[i]) marcar_objeto((Obj *)vm->nativas_por_nombre[i]);
    for (uint32_t i = 0; i < vm->n_globales; i++)
        if (vm->globales[i].nombre) marcar_objeto((Obj *)vm->globales[i].nombre);
    for (uint32_t i = 0; i < vm->n_modulos; i++) marcar(vm->modulos[i].cache);
    marcar(vm->ultimo_valor);
}

static void libera_objeto(Obj *obj) {
    if (obj->tipo == O_TEXTO) free(((Texto *)obj)->datos);
    if (obj->tipo == O_LISTA) free(((Lista *)obj)->elementos);
    if (obj->tipo == O_DICTO) {
        free(((Dicto *)obj)->entradas);
        free(((Dicto *)obj)->indice);
    }
    if (obj->tipo == O_FUNCION) free(((Cierre *)obj)->upvalues);
    if (obj->tipo == O_CLASE) {
        free(((Clase *)obj)->nombres_met);
        free(((Clase *)obj)->metodos);
    }
    if (obj->tipo == O_ANFITRION) {
        free(((Anfitrion *)obj)->nombre);
    }
    free(obj);
}

/* F8 paso 4: recolección menor. Solo recorre los objetos jóvenes: marca
 * desde las raíces sin bajar a los objetos viejos (sus hijos jóvenes se
 * alcanzan por el conjunto recordado), promueve los sobrevivientes a la
 * generación vieja y libera el resto. */
static void recolectar_menor(void) {
    gc_menor = 1;
    marcar_raices();
    for (uint32_t i = 0; i < vm->n_recordados; i++)
        marcar_hijos(vm->recordados[i]);
    gc_menor = 0;
    Obj **enlace = &vm->objetos;
    while (*enlace) {
        Obj *obj = *enlace;
        if (obj->marcado) {
            /* sobreviviente: se promueve a la generación vieja */
            obj->marcado = 0;
            *enlace = obj->siguiente;
            obj->siguiente = vm->objetos_viejos;
            vm->objetos_viejos = obj;
            obj->generacion = 1;
        } else {
            *enlace = obj->siguiente;
            libera_objeto(obj);
        }
    }
    /* los hijos jóvenes de los viejos recordados ya están promovidos o
     * libres: sus referencias viejo→joven se volvieron viejo→viejo */
    for (uint32_t i = 0; i < vm->n_recordados; i++)
        vm->recordados[i]->recordado = 0;
    vm->n_recordados = 0;
    vm->bytes_jovenes = 0;
}

static void recolectar(void) {
    marcar_raices();
    /* las funciones y sus constantes nunca se liberan: son el programa */
    size_t vivos = 0, total = 0;
    Obj **enlace = &vm->objetos;
    for (int pasada = 0; pasada < 2; pasada++) {
        if (pasada == 1) enlace = &vm->objetos_viejos;
        while (*enlace) {
            Obj *obj = *enlace;
            if (obj->marcado) {
                obj->marcado = 0;
                obj->recordado = 0;
                vivos += 1;
                enlace = &obj->siguiente;
            } else {
                *enlace = obj->siguiente;
                libera_objeto(obj);
            }
            total += 1;
        }
    }
    (void)total;
    vm->bytes_reservados = 0;
    vm->bytes_jovenes = 0;
    for (Obj *obj = vm->objetos; obj; obj = obj->siguiente) {
        vm->bytes_reservados += 32;
        vm->bytes_jovenes += 32;
    }
    for (Obj *obj = vm->objetos_viejos; obj; obj = obj->siguiente)
        vm->bytes_reservados += 32;
    vm->umbral_gc = vm->bytes_reservados * 2 + 1024 * 1024;
    vm->n_recordados = 0;
    (void)vivos;
}

static void quizas_recolectar(void) {
    if (vm->bytes_reservados > vm->umbral_gc) {
        recolectar();
        return;
    }
    if (vm->bytes_jovenes > vm->umbral_joven) recolectar_menor();
}

/* ------------------------------------------------------- operaciones */

static int textos_iguales(Texto *a, Texto *b) {
    if (a == b) return 1;
    if (a->largo != b->largo) return 0;
    return memcmp(a->datos, b->datos, a->largo) == 0;
}

/* El método 'nombre' de una clase, subiendo por la cadena de madres
 * (como buscar_metodo() en jp/interprete.py). NULL si no está. */
static Cierre *buscar_metodo_clase(Clase *clase, Texto *nombre) {
    for (Clase *c = clase; c;) {
        for (uint32_t i = 0; i < c->n_metodos; i++)
            if (textos_iguales(c->nombres_met[i], nombre)) return c->metodos[i];
        c = c->padre.etiqueta == T_OBJ ? (Clase *)c->padre.v.obj : NULL;
    }
    return NULL;
}

/* Tipos graduales (v1.27): mismas reglas y nombres que cumple_tipo() y
 * nombre_tipo() de jp/interprete.py. Un tipo desconocido no estorba. */
static int cumple_tipo(Valor v, Texto *tipo) {
    const char *t = tipo->datos;
    if (!strcmp(t, "cualquiera")) return 1;
    if (!strcmp(t, "nulo")) return v.etiqueta == T_NULO;
    if (!strcmp(t, "numero") || !strcmp(t, "número"))
        return v.etiqueta == T_INT || v.etiqueta == T_DBL;
    if (!strcmp(t, "entero")) return v.etiqueta == T_INT;
    if (!strcmp(t, "texto")) return v.etiqueta == T_OBJ && v.v.obj->tipo == O_TEXTO;
    if (!strcmp(t, "booleano")) return v.etiqueta == T_BOOL;
    if (!strcmp(t, "lista")) return v.etiqueta == T_OBJ && v.v.obj->tipo == O_LISTA;
    if (!strcmp(t, "diccionario")) return v.etiqueta == T_OBJ && v.v.obj->tipo == O_DICTO;
    if (!strcmp(t, "puntero"))
        return (v.etiqueta == T_OBJ && v.v.obj->tipo == O_PUNTERO) || v.etiqueta == T_NULO;
    if (!strcmp(t, "funcion") || !strcmp(t, "función")) {
        if (v.etiqueta != T_OBJ) return 0;
        uint8_t k = v.v.obj->tipo;
        return k == O_FUNCION || k == O_NATIVA || k == O_METODO || k == O_LIGADA || k == O_CLASE;
    }
    return 1;
}

static const char *nombre_tipo_jp(Valor v) {
    switch (v.etiqueta) {
        case T_NULO: return "nulo";
        case T_BOOL: return "booleano";
        case T_INT:
        case T_DBL: return "número";
        default: break;
    }
    switch (v.v.obj->tipo) {
        case O_TEXTO: return "texto";
        case O_LISTA: return "lista";
        case O_DICTO: return "diccionario";
        case O_PUNTERO: return "puntero";
        case O_INSTANCIA: return "objeto";
        case O_CLASE: return "clase";
        case O_FUNCION:
        case O_NATIVA:
        case O_METODO:
        case O_LIGADA: return "función";
        default: return "valor";
    }
}

static Cierre *buscar_metodo_cstr(Clase *clase, const char *nombre) {
    size_t largo = strlen(nombre);
    for (Clase *c = clase; c;) {
        for (uint32_t i = 0; i < c->n_metodos; i++)
            if (c->nombres_met[i]->largo == largo &&
                memcmp(c->nombres_met[i]->datos, nombre, largo) == 0)
                return c->metodos[i];
        c = c->padre.etiqueta == T_OBJ ? (Clase *)c->padre.v.obj : NULL;
    }
    return NULL;
}

static int iguales(Valor a, Valor b) {
    if (a.etiqueta == T_BOOL || b.etiqueta == T_BOOL) {
        return a.etiqueta == b.etiqueta && a.v.entero == b.v.entero;
    }
    if (es_numero(a) && es_numero(b)) {
        if (a.etiqueta == T_INT && b.etiqueta == T_INT) return a.v.entero == b.v.entero;
        double x = a.etiqueta == T_INT ? (double)a.v.entero : a.v.decimal;
        double y = b.etiqueta == T_INT ? (double)b.v.entero : b.v.decimal;
        return x == y;
    }
    if (a.etiqueta != b.etiqueta) return 0;
    if (a.etiqueta == T_NULO) return 1;
    if (a.etiqueta == T_OBJ) {
        Obj *oa = a.v.obj, *ob = b.v.obj;
        if (oa->tipo != ob->tipo) return 0;
        if (oa->tipo == O_TEXTO) return textos_iguales((Texto *)oa, (Texto *)ob);
        if (oa->tipo == O_LISTA) {
            Lista *la = (Lista *)oa, *lb = (Lista *)ob;
            if (la->largo != lb->largo) return 0;
            for (uint32_t i = 0; i < la->largo; i++)
                if (!iguales(la->elementos[i], lb->elementos[i])) return 0;
            return 1;
        }
        if (oa->tipo == O_DICTO) {
            Dicto *da = (Dicto *)oa, *db = (Dicto *)ob;
            if (da->largo != db->largo) return 0;
            for (uint32_t i = 0; i < da->largo; i++) {
                Valor *v = dicto_buscar(db, da->entradas[i].clave);
                if (!v || !iguales(*v, da->entradas[i].valor)) return 0;
            }
            return 1;
        }
        if (oa->tipo == O_PUNTERO)
            return ((Puntero *)oa)->direccion == ((Puntero *)ob)->direccion;
        return oa == ob; /* funciones y celdas: identidad */
    }
    return 0;
}

static void exigir_numeros(Valor a, Valor b, const char *operador, int linea) {
    Valor valores[2] = {a, b};
    for (int i = 0; i < 2; i++) {
        if (valores[i].etiqueta == T_BOOL || !es_numero(valores[i])) {
            char texto[256];
            texto_de(valores[i], texto, sizeof(texto));
            error_en(linea, "el operador '%s' espera números, recibió '%s'", operador, texto);
        }
    }
}

static double a_double(Valor v) {
    return v.etiqueta == T_INT ? (double)v.v.entero : v.v.decimal;
}

static int64_t a_entero(Valor v) {
    return v.etiqueta == T_INT ? v.v.entero : (int64_t)v.v.decimal;
}

/* suma de enteros con promoción a decimal si se desborda */
static Valor suma_enteros(int64_t a, int64_t b) {
    int64_t r;
    if (__builtin_add_overflow(a, b, &r)) return de_decimal((double)a + (double)b);
    return de_entero(r);
}

static Valor restar_enteros(int64_t a, int64_t b) {
    int64_t r;
    if (__builtin_sub_overflow(a, b, &r)) return de_decimal((double)a - (double)b);
    return de_entero(r);
}

static Valor multiplicar_enteros(int64_t a, int64_t b) {
    int64_t r;
    if (__builtin_mul_overflow(a, b, &r)) return de_decimal((double)a * (double)b);
    return de_entero(r);
}

static Valor op_suma(Valor a, Valor b, int linea) {
    /* concatenar si hay texto */
    if ((a.etiqueta == T_OBJ && a.v.obj->tipo == O_TEXTO) ||
        (b.etiqueta == T_OBJ && b.v.obj->tipo == O_TEXTO)) {
        char ta[1024], tb[1024];
        texto_de(a, ta, sizeof(ta));
        texto_de(b, tb, sizeof(tb));
        size_t la = strlen(ta), lb = strlen(tb);
        char *union_texto = memoria(la + lb + 1);
        memcpy(union_texto, ta, la);
        memcpy(union_texto + la, tb, lb + 1);
        Texto *t = nuevo_texto(union_texto);
        free(union_texto);
        return de_texto(t);
    }
    if (a.etiqueta == T_OBJ && b.etiqueta == T_OBJ && a.v.obj->tipo == O_LISTA &&
        b.v.obj->tipo == O_LISTA) {
        Lista *la = (Lista *)a.v.obj, *lb = (Lista *)b.v.obj;
        Lista *nueva = nueva_lista(la->largo + lb->largo);
        for (uint32_t i = 0; i < la->largo; i++) lista_agregar(nueva, la->elementos[i]);
        for (uint32_t i = 0; i < lb->largo; i++) lista_agregar(nueva, lb->elementos[i]);
        return de_lista(nueva);
    }
    exigir_numeros(a, b, "+", linea);
    if (a.etiqueta == T_INT && b.etiqueta == T_INT) return suma_enteros(a.v.entero, b.v.entero);
    return de_decimal(a_double(a) + a_double(b));
}

static Valor op_resta(Valor a, Valor b, int linea) {
    exigir_numeros(a, b, "-", linea);
    if (a.etiqueta == T_INT && b.etiqueta == T_INT) return restar_enteros(a.v.entero, b.v.entero);
    return de_decimal(a_double(a) - a_double(b));
}

static Valor op_mult(Valor a, Valor b, int linea) {
    if (a.etiqueta == T_OBJ && a.v.obj->tipo == O_TEXTO && es_numero(b)) {
        Texto *t = (Texto *)a.v.obj;
        int64_t veces = a_entero(b);
        if (veces < 0) veces = 0;
        if (t->largo && veces > (int64_t)(64u * 1024 * 1024) / (int64_t)t->largo)
            error_en(linea, "texto repetido demasiado grande");
        size_t total = (size_t)t->largo * (size_t)veces;
        char *datos = memoria(total + 1);
        for (int64_t i = 0; i < veces; i++) memcpy(datos + (size_t)i * t->largo, t->datos, t->largo);
        datos[total] = '\0';
        Texto *nuevo = nuevo_texto_largo(datos, (uint32_t)total);
        free(datos);
        return de_texto(nuevo);
    }
    exigir_numeros(a, b, "*", linea);
    if (a.etiqueta == T_INT && b.etiqueta == T_INT) return multiplicar_enteros(a.v.entero, b.v.entero);
    return de_decimal(a_double(a) * a_double(b));
}

static Valor op_div(Valor a, Valor b, int linea) {
    exigir_numeros(a, b, "/", linea);
    if (a.etiqueta == T_INT && b.etiqueta == T_INT) {
        if (b.v.entero == 0) error_en(linea, "división por cero");
        /* división exacta: se queda entera, como en el intérprete */
        if (a.v.entero % b.v.entero == 0) return de_entero(a.v.entero / b.v.entero);
        return de_decimal((double)a.v.entero / (double)b.v.entero);
    }
    double divisor = a_double(b);
    if (divisor == 0) error_en(linea, "división por cero");
    return de_decimal(a_double(a) / divisor);
}

/* módulo con piso (el de Python), no el truncado de C */
static Valor op_mod(Valor a, Valor b, int linea) {
    exigir_numeros(a, b, "%", linea);
    if (a.etiqueta == T_INT && b.etiqueta == T_INT) {
        if (b.v.entero == 0) error_en(linea, "módulo por cero");
        int64_t r = a.v.entero % b.v.entero;
        if (r != 0 && ((r < 0) != (b.v.entero < 0))) r += b.v.entero;
        return de_entero(r);
    }
    double divisor = a_double(b);
    if (divisor == 0) error_en(linea, "módulo por cero");
    double r = fmod(a_double(a), divisor);
    if (r != 0 && ((r < 0) != (divisor < 0))) r += divisor;
    return de_decimal(r);
}

static Valor op_potencia(Valor a, Valor b, int linea) {
    exigir_numeros(a, b, "**", linea);
    if (a.etiqueta == T_INT && b.etiqueta == T_INT && b.v.entero >= 0) {
        int64_t resultado = 1, base = a.v.entero, exponente = b.v.entero;
        int desbordo = 0;
        while (exponente > 0) {
            if (exponente & 1) {
                if (__builtin_mul_overflow(resultado, base, &resultado)) { desbordo = 1; break; }
            }
            exponente >>= 1;
            if (exponente) {
                if (__builtin_mul_overflow(base, base, &base)) { desbordo = 1; break; }
            }
        }
        if (!desbordo) return de_entero(resultado);
    }
    double base = a_double(a), exponente = a_double(b);
    if (base == 0 && exponente < 0) error_en(linea, "potencia no válida (¿0 elevado a algo negativo?)");
    double r = pow(base, exponente);
    if (isnan(r)) error_en(linea, "la potencia no dio un número real");
    return de_decimal(r);
}

/* ------------------------------------------------------------ cadenas */

static int64_t indice_normalizado(Valor indice, int64_t largo, const char *que, int linea) {
    if (indice.etiqueta == T_BOOL || !es_numero(indice))
        error_en(linea, "el índice de %s debe ser un número", que);
    int64_t i = a_entero(indice);
    if (i < 0) i += largo;
    return i;
}

/* ------------------------------------------------------------ nativas */

static long reloj_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

static Valor nativa_imprime(VM *v, int argc, Valor *args) {
    (void)v;
    for (int i = 0; i < argc; i++) {
        char texto[4096];
        texto_de(args[i], texto, sizeof(texto));
        if (i) putchar(' ');
        fputs(texto, stdout);
    }
    putchar('\n');
    return de_nulo();
}

static Valor nativa_longitud(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc != 1) error_en(0, "longitud() espera 1 argumento");
    Valor x = args[0];
    if (x.etiqueta == T_OBJ && x.v.obj->tipo == O_TEXTO) {
        Texto *t = (Texto *)x.v.obj;
        return de_entero(utf8_largo(t->datos, t->largo));
    }
    if (x.etiqueta == T_OBJ && x.v.obj->tipo == O_LISTA) return de_entero(((Lista *)x.v.obj)->largo);
    if (x.etiqueta == T_OBJ && x.v.obj->tipo == O_DICTO) return de_entero(((Dicto *)x.v.obj)->largo);
    char texto[256];
    texto_de(x, texto, sizeof(texto));
    error_en(0, "longitud() espera cadena, lista o diccionario, no '%s'", texto);
    return de_nulo();
}

static int32_t a_entero_estricto(Valor x, const char *nombre) {
    if (x.etiqueta == T_INT) return (int32_t)x.v.entero;
    if (x.etiqueta == T_DBL) return (int32_t)x.v.decimal;
    char texto[256];
    texto_de(x, texto, sizeof(texto));
    error_en(0, "%s() espera un número, no '%s'", nombre, texto);
    return 0;
}

static Valor nativa_entero(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc != 1) error_en(0, "entero() espera 1 argumento");
    Valor x = args[0];
    if (x.etiqueta == T_BOOL) error_en(0, "entero() no acepta booleanos");
    if (x.etiqueta == T_INT) return x;
    if (x.etiqueta == T_DBL) return de_entero((int64_t)x.v.decimal);
    if (x.etiqueta == T_OBJ && x.v.obj->tipo == O_TEXTO) {
        Texto *t = (Texto *)x.v.obj;
        char *fin = NULL;
        double d = strtod(t->datos, &fin);
        if (fin == t->datos) error_en(0, "entero() no puede convertir la cadena '%s'", t->datos);
        return de_entero((int64_t)d);
    }
    char texto[256];
    texto_de(x, texto, sizeof(texto));
    error_en(0, "entero() espera número o cadena, no '%s'", texto);
    return de_nulo();
}

static Valor nativa_numero(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc != 1) error_en(0, "numero() espera 1 argumento");
    Valor x = args[0];
    if (x.etiqueta == T_BOOL) error_en(0, "numero() no acepta booleanos");
    if (x.etiqueta == T_INT) return de_decimal((double)x.v.entero);
    if (x.etiqueta == T_DBL) return x;
    if (x.etiqueta == T_OBJ && x.v.obj->tipo == O_TEXTO) {
        Texto *t = (Texto *)x.v.obj;
        char *fin = NULL;
        double d = strtod(t->datos, &fin);
        if (fin == t->datos) error_en(0, "numero() no puede convertir la cadena '%s'", t->datos);
        return de_decimal(d);
    }
    char texto[256];
    texto_de(x, texto, sizeof(texto));
    error_en(0, "numero() espera número o cadena, no '%s'", texto);
    return de_nulo();
}

static Valor nativa_texto(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc != 1) error_en(0, "texto() espera 1 argumento");
    char buffer[4096];
    texto_de(args[0], buffer, sizeof(buffer));
    return de_texto(nuevo_texto(buffer));
}

static Valor nativa_tipo(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc != 1) error_en(0, "tipo() espera 1 argumento");
    Valor x = args[0];
    switch (x.etiqueta) {
        case T_NULO: return de_texto(nuevo_texto("nulo"));
        case T_BOOL: return de_texto(nuevo_texto("booleano"));
        case T_INT:
        case T_DBL: return de_texto(nuevo_texto("número"));
        default: break;
    }
    switch (x.v.obj->tipo) {
        case O_TEXTO: return de_texto(nuevo_texto("texto"));
        case O_LISTA: return de_texto(nuevo_texto("lista"));
        case O_DICTO: return de_texto(nuevo_texto("diccionario"));
        case O_FUNCION:
        case O_NATIVA:
        case O_METODO:
        case O_LIGADA: return de_texto(nuevo_texto("función"));
        case O_CLASE: return de_texto(nuevo_texto("clase"));
        case O_INSTANCIA: return de_texto(nuevo_texto("objeto"));
        case O_PUNTERO: return de_texto(nuevo_texto("puntero"));
        default: return de_texto(nuevo_texto("valor"));
    }
}

static double exigir_numero(Valor x, const char *nombre) {
    if (x.etiqueta == T_BOOL || !es_numero(x)) {
        char texto[256];
        texto_de(x, texto, sizeof(texto));
        error_en(0, "%s() espera un número, no '%s'", nombre, texto);
    }
    return a_double(x);
}

static Valor nativa_raiz(VM *v, int argc, Valor *args) {
    (void)v;
    double x = exigir_numero(args[0], "raiz");
    if (x < 0) error_en(0, "raiz() de un número negativo");
    return de_decimal(sqrt(x));
}

static Valor nativa_absoluto(VM *v, int argc, Valor *args) {
    (void)v;
    Valor x = args[0];
    if (x.etiqueta == T_INT) return de_entero(x.v.entero < 0 ? -x.v.entero : x.v.entero);
    return de_decimal(fabs(exigir_numero(x, "absoluto")));
}

static Valor nativa_piso(VM *v, int argc, Valor *args) {
    (void)v;
    Valor x = args[0];
    if (x.etiqueta == T_INT) return x;
    return de_entero((int64_t)floor(exigir_numero(x, "piso")));
}

static Valor nativa_techo(VM *v, int argc, Valor *args) {
    (void)v;
    Valor x = args[0];
    if (x.etiqueta == T_INT) return x;
    return de_entero((int64_t)ceil(exigir_numero(x, "techo")));
}

static Valor nativa_redondear(VM *v, int argc, Valor *args) {
    (void)v;
    double x = exigir_numero(args[0], "redondear");
    int cifras = argc > 1 ? a_entero_estricto(args[1], "redondear") : 0;
    double factor = pow(10, cifras);
    double r = round(x * factor) / factor;
    if (cifras <= 0 && r == floor(r) && fabs(r) < 1e18) return de_entero((int64_t)r);
    return de_decimal(r);
}

static Valor nativa_log(VM *v, int argc, Valor *args) {
    (void)v;
    double base = argc > 1 ? exigir_numero(args[1], "log") : 2.718281828459045235360287471352662;
    double x = exigir_numero(args[0], "log");
    if (x <= 0) error_en(0, "log() de un número no positivo");
    return de_decimal(log(x) / log(base));
}

static Valor nativa_exp(VM *v, int argc, Valor *args) {
    (void)v;
    return de_decimal(exp(exigir_numero(args[0], "exp")));
}

static Lista *exigir_lista_numeros(Valor x, const char *nombre) {
    if (x.etiqueta != T_OBJ || x.v.obj->tipo != O_LISTA) {
        char texto[256];
        texto_de(x, texto, sizeof(texto));
        error_en(0, "%s espera una lista de números, no '%s'", nombre, texto);
    }
    return (Lista *)x.v.obj;
}

static Valor nativa_sigmoide(VM *v, int argc, Valor *args) {
    (void)v;
    double x = exigir_numero(args[0], "sigmoide");
    double r = x >= 0 ? 1.0 / (1.0 + exp(-x)) : exp(x) / (1.0 + exp(x));
    return de_decimal(r);
}

static Valor nativa_producto_punto(VM *v, int argc, Valor *args) {
    (void)v;
    Lista *a = exigir_lista_numeros(args[0], "producto_punto()");
    Lista *b = exigir_lista_numeros(args[1], "producto_punto()");
    if (a->largo != b->largo)
        error_en(0, "producto_punto() espera listas del mismo largo (%u y %u)", a->largo, b->largo);
    double total_d = 0.0;
    int64_t total_i = 0;
    int hay_decimal = 0;
    for (uint32_t i = 0; i < a->largo; i++) {
        double x = exigir_numero(a->elementos[i], "producto_punto"), y = exigir_numero(b->elementos[i], "producto_punto");
        if (a->elementos[i].etiqueta == T_DBL || b->elementos[i].etiqueta == T_DBL) hay_decimal = 1;
        total_d += x * y;
        if (!hay_decimal) total_i += (int64_t)x * (int64_t)y;
    }
    return hay_decimal ? de_decimal(total_d) : de_entero(total_i);
}

static double suma_lista(Lista *l, const char *nombre) {
    double total = 0.0;
    for (uint32_t i = 0; i < l->largo; i++) total += exigir_numero(l->elementos[i], nombre);
    return total;
}

static Valor nativa_promedio(VM *v, int argc, Valor *args) {
    (void)v;
    Lista *l = exigir_lista_numeros(args[0], "promedio()");
    if (!l->largo) error_en(0, "promedio() espera una lista de números con al menos un valor");
    return de_decimal(suma_lista(l, "promedio()") / (double)l->largo);
}

static int comparar_doubles(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static Valor nativa_mediana(VM *v, int argc, Valor *args) {
    (void)v;
    Lista *l = exigir_lista_numeros(args[0], "mediana()");
    if (!l->largo) error_en(0, "mediana() espera una lista de números con al menos un valor");
    double *valores = memoria(sizeof(double) * l->largo);
    for (uint32_t i = 0; i < l->largo; i++) valores[i] = exigir_numero(l->elementos[i], "mediana()");
    qsort(valores, l->largo, sizeof(double), comparar_doubles);
    uint32_t m = l->largo / 2;
    double r = l->largo % 2 ? valores[m] : (valores[m - 1] + valores[m]) / 2.0;
    free(valores);
    return de_decimal(r);
}

/* dict con n, promedio, mediana, minimo, maximo, desviacion (población),
 * la misma forma que jp/estadistica.py */
static Valor nativa_resumen(VM *v, int argc, Valor *args) {
    (void)v;
    Lista *l = exigir_lista_numeros(args[0], "resumen()");
    if (!l->largo) error_en(0, "resumen() espera una lista de números con al menos un valor");
    double *valores = memoria(sizeof(double) * l->largo);
    double suma = 0, minimo = 0, maximo = 0;
    for (uint32_t i = 0; i < l->largo; i++) {
        valores[i] = exigir_numero(l->elementos[i], "resumen()");
        suma += valores[i];
        if (i == 0 || valores[i] < minimo) minimo = valores[i];
        if (i == 0 || valores[i] > maximo) maximo = valores[i];
    }
    double media = suma / (double)l->largo;
    double cuadrados = 0;
    for (uint32_t i = 0; i < l->largo; i++) cuadrados += (valores[i] - media) * (valores[i] - media);
    qsort(valores, l->largo, sizeof(double), comparar_doubles);
    uint32_t m = l->largo / 2;
    double mediana = l->largo % 2 ? valores[m] : (valores[m - 1] + valores[m]) / 2.0;
    free(valores);
    Dicto *d = nuevo_dicto();
    *vm->sp++ = de_objeto((Obj *)d); /* apoyado en la pila: raíz del GC */
    dicto_poner(d, nuevo_texto("n"), de_entero((int64_t)l->largo));
    dicto_poner(d, nuevo_texto("promedio"), de_decimal(media));
    dicto_poner(d, nuevo_texto("mediana"), de_decimal(mediana));
    dicto_poner(d, nuevo_texto("minimo"), de_decimal(minimo));
    dicto_poner(d, nuevo_texto("maximo"), de_decimal(maximo));
    dicto_poner(d, nuevo_texto("desviacion"), de_decimal(sqrt(cuadrados / (double)l->largo)));
    vm->sp--;
    return de_objeto((Obj *)d);
}


/* ---------------- matrices y vectores (jp/matrices.py) ----------------
 * Una matriz es una lista de listas de números. Se calcula en double;
 * al imprimir, los integrales salen sin decimales, como en Python. */

static int exigir_matriz(Valor x, const char *nombre, Lista ***filas_out,
                         uint32_t *f_out, uint32_t *c_out) {
    if (x.etiqueta != T_OBJ || x.v.obj->tipo != O_LISTA)
        error_en(0, "%s espera una matriz (lista de listas de números)", nombre);
    Lista *m = (Lista *)x.v.obj;
    if (m->largo == 0)
        error_en(0, "%s espera una matriz (lista de listas de números)", nombre);
    Lista **filas = memoria(sizeof(Lista *) * m->largo);
    uint32_t columnas = 0;
    for (uint32_t i = 0; i < m->largo; i++) {
        Valor fila = m->elementos[i];
        if (fila.etiqueta != T_OBJ || fila.v.obj->tipo != O_LISTA) {
            free(filas);
            error_en(0, "%s espera una matriz (lista de listas de números)", nombre);
        }
        filas[i] = (Lista *)fila.v.obj;
        if (i == 0) {
            columnas = filas[0]->largo;
            if (columnas == 0)
                error_en(0, "%s espera una matriz con al menos una columna", nombre);
        } else if (filas[i]->largo != columnas) {
            free(filas);
            error_en(0, "%s: todas las filas deben tener el mismo largo", nombre);
        }
        for (uint32_t j = 0; j < columnas; j++) {
            if (!es_numero(filas[i]->elementos[j])) {
                char texto[256];
                texto_de(filas[i]->elementos[j], texto, sizeof(texto));
                free(filas);
                error_en(0, "%s espera números, recibió '%s'", nombre, texto);
            }
        }
    }
    *filas_out = filas;
    *f_out = m->largo;
    *c_out = columnas;
    return 1;
}

static double elem(Lista **filas, uint32_t i, uint32_t j) {
    return a_double(filas[i]->elementos[j]);
}

static Lista *matriz_de(Lista **filas, uint32_t f, uint32_t c, double k, int sumar_otra, Lista **otra) {
    Lista *r = nueva_lista(f);
    for (uint32_t i = 0; i < f; i++) {
        Lista *fila = nueva_lista(c);
        for (uint32_t j = 0; j < c; j++) {
            double v = elem(filas, i, j);
            if (sumar_otra == 1) v += elem(otra, i, j);
            else if (sumar_otra == -1) v -= elem(otra, i, j);
            else if (sumar_otra == 2) v *= k;
            lista_agregar(fila, de_decimal(v));
        }
        lista_agregar(r, de_lista(fila));
    }
    return r;
}

static Valor nativa_forma(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    Lista **filas; uint32_t f, c;
    exigir_matriz(args[0], "forma()", &filas, &f, &c);
    free(filas);
    Lista *r = nueva_lista(2);
    lista_agregar(r, de_entero((int64_t)f));
    lista_agregar(r, de_entero((int64_t)c));
    return de_lista(r);
}

static Valor nativa_crear_matriz(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc < 2 || argc > 3)
        error_en(0, "crear_matriz() espera (filas, columnas) o (filas, columnas, relleno)");
    if (!es_numero(args[0]) || !es_numero(args[1]) || (argc == 3 && !es_numero(args[2])))
        error_en(0, "crear_matriz() espera números");
    int64_t f = a_entero(args[0]), c = a_entero(args[1]);
    if (f <= 0 || c <= 0) error_en(0, "crear_matriz() espera filas y columnas mayores que 0");
    Valor relleno = argc == 3 ? args[2] : de_entero(0);
    Lista *r = nueva_lista((uint32_t)f);
    for (int64_t i = 0; i < f; i++) {
        Lista *fila = nueva_lista((uint32_t)c);
        for (int64_t j = 0; j < c; j++) lista_agregar(fila, relleno);
        lista_agregar(r, de_lista(fila));
    }
    return de_lista(r);
}

static Valor nativa_identidad(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    if (!es_numero(args[0])) error_en(0, "identidad() espera números");
    int64_t n = a_entero(args[0]);
    if (n <= 0) error_en(0, "identidad() espera un número mayor que 0");
    Lista *r = nueva_lista((uint32_t)n);
    for (int64_t i = 0; i < n; i++) {
        Lista *fila = nueva_lista((uint32_t)n);
        for (int64_t j = 0; j < n; j++) lista_agregar(fila, de_entero(i == j ? 1 : 0));
        lista_agregar(r, de_lista(fila));
    }
    return de_lista(r);
}

static Valor nativa_transponer(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    Lista **filas; uint32_t f, c;
    exigir_matriz(args[0], "transponer()", &filas, &f, &c);
    Lista *r = nueva_lista(c);
    for (uint32_t j = 0; j < c; j++) {
        Lista *fila = nueva_lista(f);
        for (uint32_t i = 0; i < f; i++) lista_agregar(fila, de_decimal(elem(filas, i, j)));
        lista_agregar(r, de_lista(fila));
    }
    free(filas);
    return de_lista(r);
}

static Valor matrices_suma_resta(Valor a, Valor b, const char *nombre, int signo) {
    Lista **fa, **fb; uint32_t f1, c1, f2, c2;
    exigir_matriz(a, nombre, &fa, &f1, &c1);
    exigir_matriz(b, nombre, &fb, &f2, &c2);
    if (f1 != f2 || c1 != c2) {
        free(fa); free(fb);
        error_en(0, "%s: las formas no coinciden (%ux%u y %ux%u)", nombre, f1, c1, f2, c2);
    }
    Lista *r = matriz_de(fa, f1, c1, 0.0, signo, fb);
    free(fa); free(fb);
    return de_lista(r);
}

static Valor nativa_sumar_matrices(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    return matrices_suma_resta(args[0], args[1], "sumar_matrices()", 1);
}

static Valor nativa_restar_matrices(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    return matrices_suma_resta(args[0], args[1], "restar_matrices()", -1);
}

static Valor nativa_multiplicar_matrices(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    Lista **fa, **fb; uint32_t f1, c1, f2, c2;
    exigir_matriz(args[0], "multiplicar_matrices()", &fa, &f1, &c1);
    exigir_matriz(args[1], "multiplicar_matrices()", &fb, &f2, &c2);
    if (c1 != f2) {
        free(fa); free(fb);
        error_en(0, "multiplicar_matrices(): no se puede %ux%u por %ux%u (las columnas de la primera deben ser las filas de la segunda)", f1, c1, f2, c2);
    }
    Lista *r = nueva_lista(f1);
    for (uint32_t i = 0; i < f1; i++) {
        Lista *fila = nueva_lista(c2);
        for (uint32_t j = 0; j < c2; j++) {
            double total = 0;
            for (uint32_t k = 0; k < c1; k++) total += elem(fa, i, k) * elem(fb, k, j);
            lista_agregar(fila, de_decimal(total));
        }
        lista_agregar(r, de_lista(fila));
    }
    free(fa); free(fb);
    return de_lista(r);
}

static Valor nativa_escalar_matriz(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    if (!es_numero(args[1])) error_en(0, "escalar_matriz() espera números");
    Lista **filas; uint32_t f, c;
    exigir_matriz(args[0], "escalar_matriz()", &filas, &f, &c);
    Lista *r = matriz_de(filas, f, c, a_double(args[1]), 2, NULL);
    free(filas);
    return de_lista(r);
}

static uint32_t exigir_vector(Valor x, const char *nombre) {
    if (x.etiqueta != T_OBJ || x.v.obj->tipo != O_LISTA)
        error_en(0, "%s espera una lista de números no vacía", nombre);
    Lista *l = (Lista *)x.v.obj;
    if (l->largo == 0) error_en(0, "%s espera una lista de números no vacía", nombre);
    for (uint32_t i = 0; i < l->largo; i++)
        if (!es_numero(l->elementos[i])) {
            char texto[256];
            texto_de(l->elementos[i], texto, sizeof(texto));
            error_en(0, "%s espera números, recibió '%s'", nombre, texto);
        }
    return l->largo;
}

static Valor nativa_matriz_vector(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    Lista **filas; uint32_t f, c;
    exigir_matriz(args[0], "matriz_vector()", &filas, &f, &c);
    uint32_t n = exigir_vector(args[1], "matriz_vector()");
    if (c != n) {
        free(filas);
        error_en(0, "matriz_vector(): la matriz es de %u columnas y el vector de %u", c, n);
    }
    Lista *vec = (Lista *)args[1].v.obj;
    Lista *r = nueva_lista(f);
    for (uint32_t i = 0; i < f; i++) {
        double total = 0;
        for (uint32_t j = 0; j < c; j++) total += elem(filas, i, j) * a_double(vec->elementos[j]);
        lista_agregar(r, de_decimal(total));
    }
    free(filas);
    return de_lista(r);
}

static Valor vectores_op(Valor a, Valor b, const char *nombre, int op) {
    uint32_t na = exigir_vector(a, nombre), nb = exigir_vector(b, nombre);
    if (na != nb)
        error_en(0, "%s: los vectores deben tener el mismo largo (%u y %u)", nombre, na, nb);
    Lista *la = (Lista *)a.v.obj, *lb = (Lista *)b.v.obj;
    Lista *r = nueva_lista(na);
    for (uint32_t i = 0; i < na; i++) {
        double x = a_double(la->elementos[i]), y = a_double(lb->elementos[i]);
        lista_agregar(r, de_decimal(op == 1 ? x + y : op == -1 ? x - y : x * y));
    }
    return de_lista(r);
}

static Valor nativa_sumar_vectores(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    return vectores_op(args[0], args[1], "sumar_vectores()", 1);
}

static Valor nativa_restar_vectores(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    return vectores_op(args[0], args[1], "restar_vectores()", -1);
}

static Valor nativa_multiplicar_vectores(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    return vectores_op(args[0], args[1], "multiplicar_vectores()", 0);
}

static Valor nativa_matriz_aplicar(VM *v, int argc, Valor *args) {
    (void)argc;
    Lista **filas; uint32_t f, c;
    exigir_matriz(args[0], "matriz_aplicar()", &filas, &f, &c);
    /* el resultado se construye apoyado en la pila (raíz del GC), porque
     * cada llamada puede disparar el recolector */
    Lista *r = nueva_lista(f);
    *vm->sp++ = de_lista(r);          /* apoyado en la pila: raíz del GC */
    for (uint32_t i = 0; i < f; i++) {
        Lista *fila_r = nueva_lista(c);
        *vm->sp++ = de_lista(fila_r);
        for (uint32_t j = 0; j < c; j++) {
            Valor argumento = filas[i]->elementos[j];
            Valor aplicado = llamar_valor(args[1], 1, &argumento);
            Lista *actual = (Lista *)vm->sp[-1].v.obj;
            lista_agregar(actual, aplicado);
        }
        vm->sp--;
        lista_agregar(r, de_lista(fila_r));
    }
    vm->sp--;
    free(filas);
    return de_lista(r);
}

static Valor nativa_norma(VM *v, int argc, Valor *args) {
    (void)v;
    Lista *l = exigir_lista_numeros(args[0], "norma()");
    double total = 0.0;
    for (uint32_t i = 0; i < l->largo; i++) { double x = exigir_numero(l->elementos[i], "norma()"); total += x * x; }
    return de_decimal(sqrt(total));
}

static Valor nativa_distancia(VM *v, int argc, Valor *args) {
    (void)v;
    Lista *a = exigir_lista_numeros(args[0], "distancia()");
    Lista *b = exigir_lista_numeros(args[1], "distancia()");
    if (a->largo != b->largo)
        error_en(0, "distancia(): los vectores deben tener el mismo largo (%u y %u)", a->largo, b->largo);
    double total = 0.0;
    for (uint32_t i = 0; i < a->largo; i++) {
        double d = exigir_numero(a->elementos[i], "distancia()") - exigir_numero(b->elementos[i], "distancia()");
        total += d * d;
    }
    return de_decimal(sqrt(total));
}

static Valor nativa_softmax(VM *v, int argc, Valor *args) {
    (void)v;
    Lista *l = exigir_lista_numeros(args[0], "softmax()");
    if (!l->largo) error_en(0, "softmax() espera una lista de números no vacía");
    double mayor = exigir_numero(l->elementos[0], "softmax()");
    for (uint32_t i = 1; i < l->largo; i++) { double x = exigir_numero(l->elementos[i], "softmax()"); if (x > mayor) mayor = x; }
    Lista *salida = nueva_lista(l->largo);
    double total = 0.0;
    for (uint32_t i = 0; i < l->largo; i++) {
        double e = exp(exigir_numero(l->elementos[i], "softmax()") - mayor);
        lista_agregar(salida, de_decimal(e));
        total += e;
    }
    barrera_escritura((Obj *)salida);
    for (uint32_t i = 0; i < salida->largo; i++) salida->elementos[i] = de_decimal(a_double(salida->elementos[i]) / total);
    return de_lista(salida);
}

static Valor nativa_seno(VM *v, int argc, Valor *args) {
    (void)v;
    return de_decimal(sin(exigir_numero(args[0], "seno")));
}

static Valor nativa_coseno(VM *v, int argc, Valor *args) {
    (void)v;
    return de_decimal(cos(exigir_numero(args[0], "coseno")));
}

static Valor nativa_potencia(VM *v, int argc, Valor *args) {
    (void)v;
    return op_potencia(args[0], args[1], 0);
}

static Valor nativa_minimo(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc == 1 && args[0].etiqueta == T_OBJ && args[0].v.obj->tipo == O_LISTA) {
        Lista *l = (Lista *)args[0].v.obj;
        if (!l->largo) error_en(0, "minimo() de una lista vacía");
        Valor mejor = l->elementos[0];
        for (uint32_t i = 1; i < l->largo; i++)
            if (a_double(l->elementos[i]) < a_double(mejor)) mejor = l->elementos[i];
        return mejor;
    }
    Valor mejor = args[0];
    for (int i = 1; i < argc; i++) if (a_double(args[i]) < a_double(mejor)) mejor = args[i];
    return mejor;
}

static Valor nativa_maximo(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc == 1 && args[0].etiqueta == T_OBJ && args[0].v.obj->tipo == O_LISTA) {
        Lista *l = (Lista *)args[0].v.obj;
        if (!l->largo) error_en(0, "maximo() de una lista vacía");
        Valor mejor = l->elementos[0];
        for (uint32_t i = 1; i < l->largo; i++)
            if (a_double(l->elementos[i]) > a_double(mejor)) mejor = l->elementos[i];
        return mejor;
    }
    Valor mejor = args[0];
    for (int i = 1; i < argc; i++) if (a_double(args[i]) > a_double(mejor)) mejor = args[i];
    return mejor;
}

static Valor nativa_sumar(VM *v, int argc, Valor *args) {
    (void)v;
    Lista *l;
    if (argc == 1 && args[0].etiqueta == T_OBJ && args[0].v.obj->tipo == O_LISTA) {
        l = (Lista *)args[0].v.obj;
    } else {
        l = nueva_lista((uint32_t)argc);
        for (int i = 0; i < argc; i++) lista_agregar(l, args[i]);
    }
    Valor total = de_entero(0);
    for (uint32_t i = 0; i < l->largo; i++) total = op_suma(total, l->elementos[i], 0);
    return total;
}

static Valor nativa_pi(VM *v, int argc, Valor *args) {
    (void)v; (void)argc; (void)args;
    return de_decimal(3.14159265358979323846264338327950288);
}

static Valor nativa_reloj(VM *v, int argc, Valor *args) {
    (void)v; (void)argc; (void)args;
    return de_decimal((double)reloj_ns() / 1e9);
}

static Valor nativa_aleatorio(VM *v, int argc, Valor *args) {
    (void)argc; (void)args;
    return de_decimal((double)siguiente_aleatorio(v) / (double)18446744073709551615ULL);
}

static Valor nativa_azar(VM *v, int argc, Valor *args) {
    (void)v;
    int64_t n = a_entero_estricto(args[0], "azar");
    if (n <= 0) error_en(0, "azar() espera un número mayor que 0");
    return de_entero((int64_t)(siguiente_aleatorio(v) % (uint64_t)(unsigned)n) + 1);
}

/* Mayúsculas y minúsculas del español: ASCII más el bloque latino-1 de
 * UTF-8 (C3 xx), donde viven á é í ó ú ü ñ y sus mayúsculas. */
static Valor texto_cambiando_caja(Texto *t, int a_mayusculas) {
    char *copia = memoria(t->largo + 1);
    memcpy(copia, t->datos, t->largo + 1);
    for (uint32_t i = 0; i < t->largo;) {
        unsigned char c = (unsigned char)copia[i];
        if (c < 0x80) {
            copia[i] = (char)(a_mayusculas ? toupper(c) : tolower(c));
            i += 1;
            continue;
        }
        uint32_t ancho = utf8_ancho(c);
        if (c == 0xC3 && i + 1 < t->largo) {
            unsigned char d = (unsigned char)copia[i + 1];
            /* C3 80..9E = mayúsculas (menos 97 ×), C3 A0..BE = minúsculas (menos B7 ÷) */
            if (a_mayusculas && d >= 0xA0 && d <= 0xBE && d != 0xB7) copia[i + 1] = (char)(d - 0x20);
            else if (!a_mayusculas && d >= 0x80 && d <= 0x9E && d != 0x97) copia[i + 1] = (char)(d + 0x20);
        }
        i += ancho ? ancho : 1;
    }
    Texto *nuevo = nuevo_texto_largo(copia, t->largo);
    free(copia);
    return de_texto(nuevo);
}

static Valor nativa_mayusculas(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TEXTO)
        error_en(0, "mayusculas() espera una cadena");
    return texto_cambiando_caja((Texto *)args[0].v.obj, 1);
}

static Valor nativa_minusculas(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TEXTO)
        error_en(0, "minusculas() espera una cadena");
    return texto_cambiando_caja((Texto *)args[0].v.obj, 0);
}

static Valor nativa_recortar(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TEXTO)
        error_en(0, "recortar() espera una cadena");
    Texto *t = (Texto *)args[0].v.obj;
    uint32_t inicio = 0, fin = t->largo;
    while (inicio < fin && isspace((unsigned char)t->datos[inicio])) inicio++;
    while (fin > inicio && isspace((unsigned char)t->datos[fin - 1])) fin--;
    return de_texto(nuevo_texto_largo(t->datos + inicio, fin - inicio));
}

static Valor nativa_contiene(VM *v, int argc, Valor *args) {
    (void)v;
    Valor donde = args[0], que = args[1];
    if (donde.etiqueta == T_OBJ && donde.v.obj->tipo == O_TEXTO) {
        if (que.etiqueta != T_OBJ || que.v.obj->tipo != O_TEXTO) return de_bool(0);
        Texto *a = (Texto *)donde.v.obj, *b = (Texto *)que.v.obj;
        if (!b->largo) return de_bool(1);
        for (uint32_t i = 0; i + b->largo <= a->largo; i++)
            if (memcmp(a->datos + i, b->datos, b->largo) == 0) return de_bool(1);
        return de_bool(0);
    }
    if (donde.etiqueta == T_OBJ && donde.v.obj->tipo == O_LISTA) {
        Lista *l = (Lista *)donde.v.obj;
        for (uint32_t i = 0; i < l->largo; i++) if (iguales(l->elementos[i], que)) return de_bool(1);
        return de_bool(0);
    }
    if (donde.etiqueta == T_OBJ && donde.v.obj->tipo == O_DICTO) {
        if (que.etiqueta != T_OBJ || que.v.obj->tipo != O_TEXTO) return de_bool(0);
        return de_bool(dicto_buscar((Dicto *)donde.v.obj, (Texto *)que.v.obj) != NULL);
    }
    error_en(0, "contiene() espera texto, lista o diccionario");
    return de_nulo();
}

static Valor nativa_agregar(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_LISTA)
        error_en(0, "agregar() espera una lista");
    Lista *l = (Lista *)args[0].v.obj;
    lista_agregar(l, args[1]);
    return args[0];
}

static Valor nativa_invertir(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta == T_OBJ && args[0].v.obj->tipo == O_LISTA) {
        Lista *l = (Lista *)args[0].v.obj;
        Lista *nueva = nueva_lista(l->largo);
        for (uint32_t i = 0; i < l->largo; i++) lista_agregar(nueva, l->elementos[l->largo - 1 - i]);
        return de_lista(nueva);
    }
    if (args[0].etiqueta == T_OBJ && args[0].v.obj->tipo == O_TEXTO) {
        Texto *t = (Texto *)args[0].v.obj;
        char *copia = memoria(t->largo + 1);
        uint32_t escrito = 0, leido = 0;
        while (leido < t->largo) {
            uint32_t ancho = utf8_ancho((unsigned char)t->datos[leido]);
            if (leido + ancho > t->largo) ancho = t->largo - leido;
            memmove(copia + t->largo - leido - ancho, t->datos + leido, ancho);
            leido += ancho;
            escrito += ancho;
        }
        (void)escrito;
        copia[t->largo] = '\0';
        Texto *nuevo = nuevo_texto_largo(copia, t->largo);
        free(copia);
        return de_texto(nuevo);
    }
    error_en(0, "invertir() espera lista o texto");
    return de_nulo();
}

static Valor nativa_unir(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_LISTA)
        error_en(0, "unir() espera una lista");
    Lista *l = (Lista *)args[0].v.obj;
    const char *separador = "";
    if (argc > 1) {
        if (args[1].etiqueta != T_OBJ || args[1].v.obj->tipo != O_TEXTO)
            error_en(0, "unir() espera un separador de texto");
        separador = ((Texto *)args[1].v.obj)->datos;
    }
    size_t total = 0, largo_sep = strlen(separador);
    char trozos[4096];
    for (uint32_t i = 0; i < l->largo; i++) {
        texto_de(l->elementos[i], trozos, sizeof(trozos));
        total += strlen(trozos) + (i ? largo_sep : 0);
    }
    char *datos = memoria(total + 1);
    size_t usado = 0;
    for (uint32_t i = 0; i < l->largo; i++) {
        if (i) { memcpy(datos + usado, separador, largo_sep); usado += largo_sep; }
        texto_de(l->elementos[i], trozos, sizeof(trozos));
        size_t l_trozo = strlen(trozos);
        memcpy(datos + usado, trozos, l_trozo);
        usado += l_trozo;
    }
    datos[usado] = '\0';
    Texto *nuevo = nuevo_texto_largo(datos, (uint32_t)usado);
    free(datos);
    return de_texto(nuevo);
}

static const char *nombre_tipo_objeto(uint8_t tipo) {
    switch (tipo) {
        case O_TEXTO: return "texto";
        case O_LISTA: return "lista";
        case O_DICTO: return "diccionario";
        default: return "valor";
    }
}

static Dicto *exigir_dicto(Valor x, const char *nombre) {
    if (x.etiqueta != T_OBJ || x.v.obj->tipo != O_DICTO) {
        char texto[256];
        texto_de(x, texto, sizeof(texto));
        error_en(0, "%s() espera un diccionario, no '%s'", nombre, texto);
    }
    return (Dicto *)x.v.obj;
}

/* posición de corte como en Python: negativos cuentan desde el final
 * y todo se encaja dentro de [0, largo] */
static long ajustar_corte(long corte, long largo) {
    if (corte < 0) corte += largo;
    if (corte < 0) corte = 0;
    if (corte > largo) corte = largo;
    return corte;
}

static Valor nativa_sublista(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc < 2 || argc > 3)
        error_en(0, "sublista() espera (lista, inicio) o (lista, inicio, fin)");
    if (!es_numero(args[1]) || (argc == 3 && !es_numero(args[2])))
        error_en(0, "sublista() espera posiciones numéricas");
    Valor origen = args[0];
    if (origen.etiqueta == T_OBJ && origen.v.obj->tipo == O_LISTA) {
        Lista *l = (Lista *)origen.v.obj;
        long inicio = ajustar_corte((long)a_entero(args[1]), (long)l->largo);
        long fin = argc == 3 ? ajustar_corte((long)a_entero(args[2]), (long)l->largo)
                             : (long)l->largo;
        Lista *r = nueva_lista(fin > inicio ? (uint32_t)(fin - inicio) : 1);
        for (long i = inicio; i < fin; i++) lista_agregar(r, l->elementos[i]);
        return de_lista(r);
    }
    if (origen.etiqueta == T_OBJ && origen.v.obj->tipo == O_TEXTO) {
        Texto *t = (Texto *)origen.v.obj;
        /* los cortes son por carácter (puntos de código), como en Python */
        uint32_t *inicios = memoria(sizeof(uint32_t) * (t->largo + 1));
        uint32_t n_chars = 0;
        for (uint32_t i = 0; i < t->largo;) {
            inicios[n_chars++] = i;
            i += 1;
            while (i < t->largo && ((unsigned char)t->datos[i] & 0xC0) == 0x80) i += 1;
        }
        inicios[n_chars] = t->largo;
        long inicio = ajustar_corte((long)a_entero(args[1]), (long)n_chars);
        long fin = argc == 3 ? ajustar_corte((long)a_entero(args[2]), (long)n_chars)
                             : (long)n_chars;
        if (fin < inicio) fin = inicio;
        Valor r = de_texto(nuevo_texto_largo(t->datos + inicios[inicio],
                                             inicios[fin] - inicios[inicio]));
        vm->bytes_reservados -= sizeof(uint32_t) * (t->largo + 1);
        free(inicios);
        return r;
    }
    error_en(0, "sublista() espera una lista o un texto");
    return de_nulo();
}

static Valor nativa_claves(VM *v, int argc, Valor *args) {
    (void)v;
    Dicto *d = exigir_dicto(args[0], "claves");
    Lista *l = nueva_lista(d->largo ? d->largo : 1);
    for (uint32_t i = 0; i < d->largo; i++) lista_agregar(l, de_texto(d->entradas[i].clave));
    return de_lista(l);
}

static Valor nativa_valores(VM *v, int argc, Valor *args) {
    (void)v;
    Dicto *d = exigir_dicto(args[0], "valores");
    Lista *l = nueva_lista(d->largo ? d->largo : 1);
    for (uint32_t i = 0; i < d->largo; i++) lista_agregar(l, d->entradas[i].valor);
    return de_lista(l);
}

static Valor nativa_elementos(VM *v, int argc, Valor *args) {
    (void)v;
    Dicto *d = exigir_dicto(args[0], "elementos");
    Lista *l = nueva_lista(d->largo ? d->largo : 1);
    for (uint32_t i = 0; i < d->largo; i++) {
        Lista *par = nueva_lista(2);
        lista_agregar(par, de_texto(d->entradas[i].clave));
        lista_agregar(par, d->entradas[i].valor);
        lista_agregar(l, de_lista(par));
    }
    return de_lista(l);
}

static Valor nativa_tiene(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta == T_OBJ && args[0].v.obj->tipo == O_DICTO) {
        if (args[1].etiqueta != T_OBJ || args[1].v.obj->tipo != O_TEXTO) return de_bool(0);
        return de_bool(dicto_buscar((Dicto *)args[0].v.obj, (Texto *)args[1].v.obj) != NULL);
    }
    if (args[0].etiqueta == T_OBJ && args[0].v.obj->tipo == O_LISTA) {
        Lista *l = (Lista *)args[0].v.obj;
        for (uint32_t i = 0; i < l->largo; i++) if (iguales(l->elementos[i], args[1])) return de_bool(1);
        return de_bool(0);
    }
    if (args[0].etiqueta == T_OBJ && args[0].v.obj->tipo == O_TEXTO) {
        if (args[1].etiqueta != T_OBJ || args[1].v.obj->tipo != O_TEXTO) return de_bool(0);
        Texto *a = (Texto *)args[0].v.obj, *b = (Texto *)args[1].v.obj;
        for (uint32_t i = 0; i + b->largo <= a->largo; i++)
            if (memcmp(a->datos + i, b->datos, b->largo) == 0) return de_bool(1);
        return de_bool(0);
    }
    char texto[256];
    texto_de(args[0], texto, sizeof(texto));
    error_en(0, "tiene() espera diccionario, lista o texto, no '%s'", texto);
    return de_nulo();
}

static Valor nativa_separar(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TEXTO)
        error_en(0, "separar() espera una cadena");
    Texto *t = (Texto *)args[0].v.obj;
    Lista *l = nueva_lista(8);
    *vm->sp++ = de_lista(l); /* apoyado en la pila: raíz del GC */
    if (argc < 2) {
        /* split() de Python: sin separador, corta por espacios y descarta vacíos */
        uint32_t i = 0;
        while (i < t->largo) {
            while (i < t->largo && isspace((unsigned char)t->datos[i])) i++;
            uint32_t inicio = i;
            while (i < t->largo && !isspace((unsigned char)t->datos[i])) i++;
            if (i > inicio)
                lista_agregar(l, de_texto(nuevo_texto_largo(t->datos + inicio, i - inicio)));
        }
        vm->sp--;
        return de_lista(l);
    }
    if (args[1].etiqueta != T_OBJ || args[1].v.obj->tipo != O_TEXTO)
        error_en(0, "separar() espera un separador de texto");
    Texto *sep = (Texto *)args[1].v.obj;
    if (sep->largo == 0) {
        for (uint32_t i = 0; i < t->largo; i++)
            lista_agregar(l, de_texto(nuevo_texto_largo(t->datos + i, 1)));
        vm->sp--;
        return de_lista(l);
    }
    uint32_t inicio = 0;
    while (inicio <= t->largo) {
        uint32_t i = inicio;
        int encontrado = -1;
        while (i + sep->largo <= t->largo) {
            if (memcmp(t->datos + i, sep->datos, sep->largo) == 0) { encontrado = (int)i; break; }
            i++;
        }
        if (encontrado < 0) {
            lista_agregar(l, de_texto(nuevo_texto_largo(t->datos + inicio, t->largo - inicio)));
            break;
        }
        lista_agregar(l, de_texto(nuevo_texto_largo(t->datos + inicio, (uint32_t)encontrado - inicio)));
        inicio = (uint32_t)encontrado + sep->largo;
    }
    vm->sp--;
    return de_lista(l);
}

static Valor nativa_reemplazar(VM *v, int argc, Valor *args) {
    (void)v;
    for (int i = 0; i < 3; i++)
        if (args[i].etiqueta != T_OBJ || args[i].v.obj->tipo != O_TEXTO)
            error_en(0, "reemplazar() espera tres cadenas");
    Texto *t = (Texto *)args[0].v.obj, *viejo = (Texto *)args[1].v.obj, *nuevo = (Texto *)args[2].v.obj;
    if (viejo->largo == 0)
        error_en(0, "reemplazar() no acepta un texto vacío que reemplazar");
    size_t capacidad = (size_t)t->largo + 1;
    char *salida = memoria(capacidad);
    size_t usado = 0;
    for (uint32_t i = 0; i < t->largo; ) {
        if (i + viejo->largo <= t->largo && memcmp(t->datos + i, viejo->datos, viejo->largo) == 0) {
            if (usado + nuevo->largo + 1 > capacidad) {
                capacidad = (usado + nuevo->largo + 1) * 2;
                salida = realloc(salida, capacidad);
            }
            memcpy(salida + usado, nuevo->datos, nuevo->largo);
            usado += nuevo->largo;
            i += viejo->largo;
        } else {
            salida[usado++] = t->datos[i++];
        }
    }
    salida[usado] = '\0';
    Texto *resultado = nuevo_texto_largo(salida, (uint32_t)usado);
    free(salida);
    return de_texto(resultado);
}

static Valor nativa_subtexto(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TEXTO)
        error_en(0, "subtexto() espera una cadena");
    Texto *t = (Texto *)args[0].v.obj;
    if (args[1].etiqueta == T_BOOL || !es_numero(args[1]))
        error_en(0, "subtexto() espera números para inicio y fin");
    uint32_t caracteres = utf8_largo(t->datos, t->largo);
    int64_t inicio = a_entero(args[1]);
    int64_t fin = argc > 2 ? (args[2].etiqueta == T_BOOL || !es_numero(args[2])
                                  ? (error_en(0, "subtexto() espera números para inicio y fin"), 0)
                                  : a_entero(args[2]))
                           : (int64_t)caracteres;
    if (inicio < 0) inicio += caracteres;
    if (fin < 0) fin += caracteres;
    if (inicio < 0) inicio = 0;
    if (fin > (int64_t)caracteres) fin = caracteres;
    if (fin < inicio) fin = inicio;
    uint32_t desde = utf8_byte_de(t->datos, t->largo, (uint32_t)inicio);
    uint32_t hasta = utf8_byte_de(t->datos, t->largo, (uint32_t)fin);
    return de_texto(nuevo_texto_largo(t->datos + desde, hasta - desde));
}

static Valor nativa_letra(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TEXTO)
        error_en(0, "letra() espera una cadena");
    Texto *t = (Texto *)args[0].v.obj;
    if (args[1].etiqueta == T_BOOL || !es_numero(args[1]))
        error_en(0, "letra() espera una posición numérica");
    int64_t i = a_entero(args[1]);
    uint32_t caracteres = utf8_largo(t->datos, t->largo);
    if (i < 0) i += caracteres;
    if (i < 0 || i >= (int64_t)caracteres)
        error_en(0, "índice fuera de rango: %lld (cadena de %u caracteres)", (long long)i, caracteres);
    uint32_t inicio = utf8_byte_de(t->datos, t->largo, (uint32_t)i);
    uint32_t ancho = utf8_ancho((unsigned char)t->datos[inicio]);
    return de_texto(nuevo_texto_largo(t->datos + inicio, ancho));
}

static Valor nativa_empezar_con(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TEXTO ||
        args[1].etiqueta != T_OBJ || args[1].v.obj->tipo != O_TEXTO)
        error_en(0, "empezar_con() espera dos cadenas");
    Texto *t = (Texto *)args[0].v.obj, *p = (Texto *)args[1].v.obj;
    return de_bool(p->largo <= t->largo && memcmp(t->datos, p->datos, p->largo) == 0);
}

static Valor nativa_terminar_con(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TEXTO ||
        args[1].etiqueta != T_OBJ || args[1].v.obj->tipo != O_TEXTO)
        error_en(0, "terminar_con() espera dos cadenas");
    Texto *t = (Texto *)args[0].v.obj, *s = (Texto *)args[1].v.obj;
    return de_bool(s->largo <= t->largo &&
                   memcmp(t->datos + (t->largo - s->largo), s->datos, s->largo) == 0);
}

static Valor nativa_buscar(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TEXTO ||
        args[1].etiqueta != T_OBJ || args[1].v.obj->tipo != O_TEXTO)
        error_en(0, "buscar() espera dos cadenas");
    Texto *t = (Texto *)args[0].v.obj, *aguja = (Texto *)args[1].v.obj;
    if (aguja->largo == 0) return de_entero(0);
    for (uint32_t i = 0; i + aguja->largo <= t->largo; i++)
        if (memcmp(t->datos + i, aguja->datos, aguja->largo) == 0)
            return de_entero(utf8_caracter_de(t->datos, i));
    return de_entero(-1);
}

static Valor nativa_repetir(VM *v, int argc, Valor *args) {
    (void)v;
    int64_t veces = a_entero_estricto(args[1], "repetir");
    if (veces < 0) veces = 0;
    if (args[0].etiqueta == T_OBJ && args[0].v.obj->tipo == O_LISTA) {
        Lista *l = (Lista *)args[0].v.obj;
        Lista *nueva = nueva_lista((uint32_t)(l->largo * veces + 1));
        for (int64_t k = 0; k < veces; k++)
            for (uint32_t i = 0; i < l->largo; i++) lista_agregar(nueva, l->elementos[i]);
        return de_lista(nueva);
    }
    return op_mult(args[0], de_entero(veces), 0);
}

static Valor nativa_indice_de(VM *v, int argc, Valor *args) {
    (void)v;
    Valor secuencia = args[0], valor = args[1];
    if (secuencia.etiqueta == T_OBJ && secuencia.v.obj->tipo == O_LISTA) {
        Lista *l = (Lista *)secuencia.v.obj;
        for (uint32_t i = 0; i < l->largo; i++) if (iguales(l->elementos[i], valor)) return de_entero(i);
        return de_entero(-1);
    }
    if (secuencia.etiqueta == T_OBJ && secuencia.v.obj->tipo == O_TEXTO) {
        if (valor.etiqueta != T_OBJ || valor.v.obj->tipo != O_TEXTO) return de_entero(-1);
        Texto *t = (Texto *)secuencia.v.obj, *b = (Texto *)valor.v.obj;
        if (b->largo == 0) return de_entero(0);
        for (uint32_t i = 0; i + b->largo <= t->largo; i++)
            if (memcmp(t->datos + i, b->datos, b->largo) == 0)
                return de_entero(utf8_caracter_de(t->datos, i));
        return de_entero(-1);
    }
    error_en(0, "indice_de() espera lista o texto");
    return de_nulo();
}

static Valor nativa_insertar(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_LISTA)
        error_en(0, "insertar() espera una lista");
    Lista *l = (Lista *)args[0].v.obj;
    if (args[1].etiqueta == T_BOOL || !es_numero(args[1]))
        error_en(0, "insertar() espera un índice numérico");
    int64_t i = a_entero(args[1]);
    if (i < 0) i += l->largo;
    if (i < 0) i = 0;
    if (i > (int64_t)l->largo) i = l->largo;
    lista_agregar(l, de_nulo());
    barrera_escritura((Obj *)l);
    for (uint32_t k = l->largo - 1; k > (uint32_t)i; k--) l->elementos[k] = l->elementos[k - 1];
    l->elementos[i] = args[2];
    return args[0];
}

static Valor nativa_quitar(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_LISTA)
        error_en(0, "quitar() espera una lista");
    Lista *l = (Lista *)args[0].v.obj;
    if (l->largo == 0) error_en(0, "quitar() de una lista vacía");
    int64_t i = -1;
    if (argc > 1) {
        if (args[1].etiqueta == T_BOOL || !es_numero(args[1]))
            error_en(0, "quitar() espera un índice numérico");
        i = a_entero(args[1]);
        if (i < 0) i += l->largo;
        if (i < 0 || i >= (int64_t)l->largo)
            error_en(0, "índice fuera de rango: %lld (lista de %u elementos)", (long long)i, l->largo);
    } else {
        i = (int64_t)l->largo - 1;
    }
    Valor quitado = l->elementos[i];
    barrera_escritura((Obj *)l);
    for (uint32_t k = (uint32_t)i; k + 1 < l->largo; k++) l->elementos[k] = l->elementos[k + 1];
    l->largo -= 1;
    return quitado;
}

static Valor nativa_eliminar(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_LISTA)
        error_en(0, "eliminar() espera una lista");
    Lista *l = (Lista *)args[0].v.obj;
    for (uint32_t i = 0; i < l->largo; i++) {
        if (iguales(l->elementos[i], args[1])) {
            barrera_escritura((Obj *)l);
            for (uint32_t k = i; k + 1 < l->largo; k++) l->elementos[k] = l->elementos[k + 1];
            l->largo -= 1;
            return de_bool(1);
        }
    }
    return de_bool(0);
}

static Valor nativa_esperar_tarea(VM *v, int argc, Valor *args); /* adelante: definida con las tareas */

static Valor nativa_esperar(VM *v, int argc, Valor *args) {
    (void)v;
    /* esperar(tarea) espera a que la tarea termine y devuelve su resultado;
     * esperar(segundos) pausa el programa. El mismo nombre, dos sentidos. */
    if (argc > 0 && args[0].etiqueta == T_OBJ && args[0].v.obj->tipo == O_TAREA)
        return nativa_esperar_tarea(v, argc, args);
    double segundos = argc ? exigir_numero(args[0], "esperar") : 0;
    if (segundos > 0) {
        struct timespec peticion;
        peticion.tv_sec = (time_t)segundos;
        peticion.tv_nsec = (long)((segundos - (double)peticion.tv_sec) * 1e9);
        run_soltar();
        nanosleep(&peticion, NULL);
        run_tomar();
    }
    return de_nulo();
}

/* ------------------------------------------------------------ archivos
 * Las mismas nativas que jp/archivos.py: leer, escribir, agregar, existe,
 * tamaño y lista de una carpeta. */

static Texto *ruta_de(Valor x) {
    if (x.etiqueta != T_OBJ || x.v.obj->tipo != O_TEXTO || ((Texto *)x.v.obj)->largo == 0)
        error_en(0, "se esperaba una ruta de archivo en texto");
    return (Texto *)x.v.obj;
}

static Valor nativa_leer_archivo(VM *v, int argc, Valor *args) {
    (void)v;
    Texto *ruta = ruta_de(args[0]);
    FILE *a = fopen(ruta->datos, "rb");
    if (!a) {
        if (errno == EISDIR) error_en(0, "es una carpeta, no un archivo: %s", ruta->datos);
        error_en(0, "no existe el archivo: %s", ruta->datos);
    }
    size_t capacidad = 4096, usado = 0;
    char *datos = memoria(capacidad);
    for (;;) {
        if (usado == capacidad) { capacidad *= 2; datos = realloc(datos, capacidad); }
        size_t leidos = fread(datos + usado, 1, capacidad - usado, a);
        usado += leidos;
        if (leidos == 0) break;
    }
    fclose(a);
    Texto *resultado = nuevo_texto_largo(datos, (uint32_t)usado);
    free(datos);
    return de_texto(resultado);
}

static Valor escribir_texto(Texto *ruta, Valor contenido, const char *modo) {
    FILE *a = fopen(ruta->datos, modo);
    if (!a) error_en(0, "no se pudo escribir %s: %s", ruta->datos, strerror(errno));
    int bien = 1;
    if (contenido.etiqueta == T_OBJ && contenido.v.obj->tipo == O_TEXTO) {
        Texto *x = (Texto *)contenido.v.obj;
        bien = fwrite(x->datos, 1, x->largo, a) == x->largo;
    } else {
        char *texto = memoria(65536);
        texto_de(contenido, texto, 65536);
        size_t largo = strlen(texto);
        bien = fwrite(texto, 1, largo, a) == largo;
        free(texto);
    }
    fclose(a);
    if (!bien) error_en(0, "no se pudo escribir %s", ruta->datos);
    return de_bool(1);
}

static Valor nativa_escribir_archivo(VM *v, int argc, Valor *args) {
    (void)v;
    return escribir_texto(ruta_de(args[0]), args[1], "wb");
}

static Valor nativa_agregar_archivo(VM *v, int argc, Valor *args) {
    (void)v;
    return escribir_texto(ruta_de(args[0]), args[1], "ab");
}

static Valor nativa_existe_archivo(VM *v, int argc, Valor *args) {
    (void)v;
    return de_bool(access(ruta_de(args[0])->datos, F_OK) == 0);
}

static Valor nativa_tamano_archivo(VM *v, int argc, Valor *args) {
    (void)v;
    struct stat info;
    const char *ruta = ruta_de(args[0])->datos;
    if (stat(ruta, &info) != 0) return de_entero(0);
    return de_entero((int64_t)info.st_size);
}

static int comparar_entradas(const void *a, const void *b) {
    return strcmp((*(struct dirent *const *)a)->d_name, (*(struct dirent *const *)b)->d_name);
}

static Valor nativa_lista_archivos(VM *v, int argc, Valor *args) {
    (void)v;
    const char *ruta = (argc > 0 && args[0].etiqueta != T_NULO) ? ruta_de(args[0])->datos : ".";
    DIR *carpeta = opendir(ruta);
    if (!carpeta) error_en(0, "no es una carpeta: %s", ruta);
    size_t cantidad = 0, capacidad = 16;
    struct dirent **entradas = memoria(sizeof(struct dirent *) * capacidad);
    struct dirent *entrada;
    while ((entrada = readdir(carpeta)) != NULL) {
        if (strcmp(entrada->d_name, ".") == 0 || strcmp(entrada->d_name, "..") == 0) continue;
        if (cantidad == capacidad) {
            capacidad *= 2;
            entradas = realloc(entradas, sizeof(struct dirent *) * capacidad);
        }
        entradas[cantidad] = memoria(sizeof(struct dirent));
        memcpy(entradas[cantidad], entrada, sizeof(struct dirent));
        cantidad += 1;
    }
    closedir(carpeta);
    qsort(entradas, cantidad, sizeof(struct dirent *), comparar_entradas);
    Lista *l = nueva_lista(cantidad ? (uint32_t)cantidad : 1);
    *vm->sp++ = de_lista(l); /* apoyado en la pila: raíz del GC */
    for (size_t i = 0; i < cantidad; i++) {
        lista_agregar(l, de_texto(nuevo_texto(entradas[i]->d_name)));
        free(entradas[i]);
    }
    free(entradas);
    vm->sp--;
    return de_lista(l);
}

/* ---------------------------------------------------------------- JSON
 * json_leer (texto -> valores de JP) y json_texto (valores de JP -> texto),
 * como jp/red.py. Sin red: el JSON es análisis y composición de texto. */

typedef struct {
    Texto *texto;
    uint32_t pos;
} Json;

static Valor json_valor(Json *j);

static void json_saltar(Json *j) {
    while (j->pos < j->texto->largo && isspace((unsigned char)j->texto->datos[j->pos])) j->pos++;
}

static void json_exigir(Json *j, char c) {
    json_saltar(j);
    if (j->pos >= j->texto->largo || j->texto->datos[j->pos] != c)
        error_en(0, "el JSON no es válido (se esperaba '%c' en la posición %u)", c, j->pos);
    j->pos++;
}

static Valor json_cadena(Json *j) {
    json_exigir(j, '"');
    size_t capacidad = 32, usado = 0;
    char *salida = memoria(capacidad);
    while (j->pos < j->texto->largo && j->texto->datos[j->pos] != '"') {
        char c = j->texto->datos[j->pos++];
        if (c == '\\') {
            if (j->pos >= j->texto->largo) break;
            char e = j->texto->datos[j->pos++];
            if (e == 'n') c = '\n';
            else if (e == 't') c = '\t';
            else if (e == 'r') c = '\r';
            else if (e == 'b') c = '\b';
            else if (e == 'f') c = '\f';
            else if (e == 'u') {
                if (j->pos + 4 > j->texto->largo) error_en(0, "el JSON no es válido (\\u incompleto)");
                char hex[5] = {j->texto->datos[j->pos], j->texto->datos[j->pos + 1],
                               j->texto->datos[j->pos + 2], j->texto->datos[j->pos + 3], 0};
                j->pos += 4;
                unsigned punto = (unsigned)strtoul(hex, NULL, 16);
                if (usado + 4 >= capacidad) { capacidad *= 2; salida = realloc(salida, capacidad); }
                if (punto < 0x80) salida[usado++] = (char)punto;
                else if (punto < 0x800) {
                    salida[usado++] = (char)(0xC0 | (punto >> 6));
                    salida[usado++] = (char)(0x80 | (punto & 0x3F));
                } else {
                    salida[usado++] = (char)(0xE0 | (punto >> 12));
                    salida[usado++] = (char)(0x80 | ((punto >> 6) & 0x3F));
                    salida[usado++] = (char)(0x80 | (punto & 0x3F));
                }
                continue;
            }
        }
        if (usado + 4 >= capacidad) { capacidad *= 2; salida = realloc(salida, capacidad); }
        salida[usado++] = c;
    }
    json_exigir(j, '"');
    Texto *resultado = nuevo_texto_largo(salida, (uint32_t)usado);
    free(salida);
    return de_texto(resultado);
}

static Valor json_valor(Json *j) {
    json_saltar(j);
    if (j->pos >= j->texto->largo) error_en(0, "el JSON no es válido (terminó antes de tiempo)");
    char c = j->texto->datos[j->pos];
    if (c == '{') {
        j->pos++;
        Dicto *d = nuevo_dicto();
        *vm->sp++ = de_objeto((Obj *)d); /* apoyado en la pila: raíz del GC */
        json_saltar(j);
        if (j->pos < j->texto->largo && j->texto->datos[j->pos] == '}') { j->pos++; vm->sp--; return de_objeto((Obj *)d); }
        for (;;) {
            Valor clave = json_cadena(j);
            json_exigir(j, ':');
            dicto_poner(d, (Texto *)clave.v.obj, json_valor(j));
            json_saltar(j);
            if (j->pos < j->texto->largo && j->texto->datos[j->pos] == ',') { j->pos++; continue; }
            json_exigir(j, '}');
            vm->sp--;
            return de_objeto((Obj *)d);
        }
    }
    if (c == '[') {
        j->pos++;
        Lista *l = nueva_lista(8);
        *vm->sp++ = de_lista(l); /* apoyado en la pila: raíz del GC */
        json_saltar(j);
        if (j->pos < j->texto->largo && j->texto->datos[j->pos] == ']') { j->pos++; vm->sp--; return de_lista(l); }
        for (;;) {
            lista_agregar(l, json_valor(j));
            json_saltar(j);
            if (j->pos < j->texto->largo && j->texto->datos[j->pos] == ',') { j->pos++; continue; }
            json_exigir(j, ']');
            vm->sp--;
            return de_lista(l);
        }
    }
    if (c == '"') return json_cadena(j);
    if (j->texto->largo - j->pos >= 4 && memcmp(j->texto->datos + j->pos, "true", 4) == 0) { j->pos += 4; return de_bool(1); }
    if (j->texto->largo - j->pos >= 5 && memcmp(j->texto->datos + j->pos, "false", 5) == 0) { j->pos += 5; return de_bool(0); }
    if (j->texto->largo - j->pos >= 4 && memcmp(j->texto->datos + j->pos, "null", 4) == 0) { j->pos += 4; return de_nulo(); }
    if (strchr("+-0123456789", c)) {
        const char *inicio = j->texto->datos + j->pos;
        char *fin = NULL;
        long long entero = strtoll(inicio, &fin, 10);
        if (fin && (*fin == '.' || *fin == 'e' || *fin == 'E')) {
            double decimal = strtod(inicio, &fin);
            j->pos += (uint32_t)(fin - inicio);
            return de_decimal(decimal);
        }
        if (fin == inicio) error_en(0, "el JSON no es válido (número mal formado)");
        j->pos += (uint32_t)(fin - inicio);
        return de_entero((int64_t)entero);
    }
    error_en(0, "el JSON no es válido (no entiendo '%c' en la posición %u)", c, j->pos);
    return de_nulo();
}

static Valor nativa_json_leer(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TEXTO)
        error_en(0, "json_leer() espera una cadena de texto");
    Json j = {(Texto *)args[0].v.obj, 0};
    Valor resultado = json_valor(&j);
    json_saltar(&j);
    if (j.pos != j.texto->largo) error_en(0, "el JSON no es válido (sobra texto al final)");
    return resultado;
}

/* --- json_texto: serializa con la misma forma que json.dumps --- */

typedef struct {
    char *datos;
    size_t usado;
    size_t capacidad;
} Buffer;

static void buffer_agregar(Buffer *b, const char *texto) {
    size_t largo = strlen(texto);
    if (b->usado + largo + 1 > b->capacidad) {
        while (b->capacidad < b->usado + largo + 1) b->capacidad *= 2;
        b->datos = realloc(b->datos, b->capacidad);
    }
    memcpy(b->datos + b->usado, texto, largo);
    b->usado += largo;
    b->datos[b->usado] = '\0';
}

static void json_escribir_cadena(Buffer *b, Texto *t) {
    buffer_agregar(b, "\"");
    char trozo[16];
    for (uint32_t i = 0; i < t->largo; i++) {
        unsigned char c = (unsigned char)t->datos[i];
        if (c == '"') buffer_agregar(b, "\\\"");
        else if (c == '\\') buffer_agregar(b, "\\\\");
        else if (c == '\n') buffer_agregar(b, "\\n");
        else if (c == '\r') buffer_agregar(b, "\\r");
        else if (c == '\t') buffer_agregar(b, "\\t");
        else if (c < 0x20) { snprintf(trozo, sizeof(trozo), "\\u%04x", c); buffer_agregar(b, trozo); }
        else { trozo[0] = (char)c; trozo[1] = '\0'; buffer_agregar(b, trozo); }
    }
    buffer_agregar(b, "\"");
}

static void json_escribir_numero(Buffer *b, Valor v) {
    char numero[64];
    if (v.etiqueta == T_INT) {
        snprintf(numero, sizeof(numero), "%lld", (long long)v.v.entero);
    } else {
        double d = v.v.decimal;
        if (d == floor(d) && fabs(d) < 1e15) {
            snprintf(numero, sizeof(numero), "%.0f", d);
        } else {
            for (int precision = 15; precision <= 17; precision++) {
                snprintf(numero, sizeof(numero), "%.*g", precision, d);
                if (strtod(numero, NULL) == d) break;
            }
            /* Python escribe los exponentes como 'e+20' / 'e-07' */
            for (char *p = numero; *p; p++) {
                if (*p != 'e' && *p != 'E') continue;
                char *signo = p + 1;
                if (*signo != '+' && *signo != '-') {
                    memmove(signo + 1, signo, strlen(signo) + 1);
                    *signo = '+';
                }
                if (signo[1] != '-' && signo[1] != '\0' && signo[2] == '\0') {
                    memmove(signo + 2, signo + 1, 2);
                    signo[1] = '0';
                }
                break;
            }
        }
    }
    buffer_agregar(b, numero);
}

static void json_escribir_valor(Buffer *b, Valor v) {
    if (v.etiqueta == T_NULO) { buffer_agregar(b, "null"); return; }
    if (v.etiqueta == T_BOOL) { buffer_agregar(b, v.v.entero ? "true" : "false"); return; }
    if (v.etiqueta == T_INT || v.etiqueta == T_DBL) { json_escribir_numero(b, v); return; }
    if (v.etiqueta != T_OBJ) { buffer_agregar(b, "null"); return; }
    switch (v.v.obj->tipo) {
        case O_TEXTO:
            json_escribir_cadena(b, (Texto *)v.v.obj);
            return;
        case O_LISTA: {
            Lista *l = (Lista *)v.v.obj;
            buffer_agregar(b, "[");
            for (uint32_t i = 0; i < l->largo; i++) {
                if (i) buffer_agregar(b, ", ");
                json_escribir_valor(b, l->elementos[i]);
            }
            buffer_agregar(b, "]");
            return;
        }
        case O_DICTO: {
            Dicto *d = (Dicto *)v.v.obj;
            buffer_agregar(b, "{");
            for (uint32_t i = 0; i < d->largo; i++) {
                if (i) buffer_agregar(b, ", ");
                json_escribir_cadena(b, d->entradas[i].clave);
                buffer_agregar(b, ": ");
                json_escribir_valor(b, d->entradas[i].valor);
            }
            buffer_agregar(b, "}");
            return;
        }
        default: {
            char texto[256];
            texto_de(v, texto, sizeof(texto));
            error_en(0, "json_texto() no sabe serializar '%s'", texto);
            return;
        }
    }
}

static Valor nativa_json_texto(VM *v, int argc, Valor *args) {
    (void)v;
    Buffer b;
    b.datos = memoria(64);
    b.usado = 0;
    b.capacidad = 64;
    b.datos[0] = '\0';
    json_escribir_valor(&b, args[0]);
    Texto *resultado = nuevo_texto_largo(b.datos, (uint32_t)b.usado);
    free(b.datos);
    return de_texto(resultado);
}

/* Argumentos de la línea de comandos que ve el programa (todo lo que va
 * después del archivo): los devuelve argumentos(). */
static Valor nativa_argumentos(VM *v, int argc, Valor *args) {
    (void)v;
    (void)argc;
    (void)args;
    Lista *l = nueva_lista(8);
    *vm->sp++ = de_lista(l); /* apoyado en la pila: raíz del GC */
    for (int i = 0; i < v->n_args_programa; i++)
        lista_agregar(l, de_texto(nuevo_texto_largo(v->args_programa[i], (uint32_t)strlen(v->args_programa[i]))));
    vm->sp--;
    return de_lista(l);
}

static Valor nativa_salir(VM *v, int argc, Valor *args) {
    (void)v;
    int codigo = argc > 0 ? (int)a_entero_estricto(args[0], "salir") : 0;
    fflush(stdout);
    exit(codigo);
    return de_nulo();
}

/* Recorrido genérico de lo que acepta 'para': listas, textos (por carácter)
 * y diccionarios (por clave). Lo usan enumerar() y zip(). */
static uint32_t largo_recorrible(Valor v, const char *funcion) {
    if (v.etiqueta == T_OBJ) {
        if (v.v.obj->tipo == O_LISTA) return ((Lista *)v.v.obj)->largo;
        if (v.v.obj->tipo == O_TEXTO) return utf8_largo(((Texto *)v.v.obj)->datos, ((Texto *)v.v.obj)->largo);
        if (v.v.obj->tipo == O_DICTO) return ((Dicto *)v.v.obj)->largo;
    }
    error_en(0, "%s() espera una lista, un texto o un diccionario", funcion);
    return 0;
}

static Valor elemento_recorrible(Valor v, uint32_t i) {
    if (v.v.obj->tipo == O_LISTA) return ((Lista *)v.v.obj)->elementos[i];
    if (v.v.obj->tipo == O_DICTO) return de_texto(((Dicto *)v.v.obj)->entradas[i].clave);
    Texto *t = (Texto *)v.v.obj;
    uint32_t desde = utf8_byte_de(t->datos, t->largo, i);
    uint32_t hasta = utf8_byte_de(t->datos, t->largo, i + 1);
    return de_texto(nuevo_texto_largo(t->datos + desde, hasta - desde));
}

static Valor nativa_enumerar(VM *v, int argc, Valor *args) {
    (void)v;
    uint32_t largo = largo_recorrible(args[0], "enumerar");
    int64_t inicio = argc > 1 ? a_entero_estricto(args[1], "enumerar") : 0;
    Lista *l = nueva_lista(largo ? largo : 1);
    for (uint32_t i = 0; i < largo; i++) {
        Lista *par = nueva_lista(2);
        lista_agregar(par, de_entero(inicio + (int64_t)i));
        lista_agregar(par, elemento_recorrible(args[0], i));
        lista_agregar(l, de_lista(par));
    }
    return de_lista(l);
}

/* a_diccionario([[clave, valor], ...]): lo que hay detrás de las
 * comprensiones de diccionario {k: v para ...}. */
static Valor nativa_a_diccionario(VM *v, int argc, Valor *args) {
    (void)v;
    (void)argc;
    uint32_t largo = largo_recorrible(args[0], "a_diccionario");
    Dicto *d = nuevo_dicto();
    for (uint32_t i = 0; i < largo; i++) {
        Valor par = elemento_recorrible(args[0], i);
        if (par.etiqueta != T_OBJ || par.v.obj->tipo != O_LISTA || ((Lista *)par.v.obj)->largo != 2)
            error_en(0, "a_diccionario() espera pares [clave, valor]");
        Lista *l = (Lista *)par.v.obj;
        if (l->elementos[0].etiqueta != T_OBJ || l->elementos[0].v.obj->tipo != O_TEXTO)
            error_en(0, "la clave de un diccionario debe ser texto");
        dicto_poner(d, (Texto *)l->elementos[0].v.obj, l->elementos[1]);
    }
    return de_objeto((Obj *)d);
}

/* ------------------------------------------------- FFI: bloque `externo` */

/* El parser convierte cada declaración de `externo "lib" { ... }` en una
 * función JP normal que llama aquí con la firma como texto:
 *
 *   _externo_llamar("libz", "crc32", "entero", "entero,puntero,entero", a, b, c)
 *
 * De ahí salen el dlopen/LoadLibrary, la búsqueda del símbolo y el paso de
 * argumentos. El tipo `puntero` es un objeto opaco (O_PUNTERO).
 */

static void *intentar_cargar(const char *ruta) {
#if defined(_WIN32)
    return (void *)LoadLibraryA(ruta);
#else
    return dlopen(ruta, RTLD_NOW | RTLD_GLOBAL);
#endif
}

static void *abrir_biblioteca(const char *nombre) {
    char ruta[512];
    void *manejador = NULL;
    /* "c" es el runtime de C de la plataforma: lo que hace falta el 90% de
     * las veces (strlen, abs, malloc, getenv...). */
    if (!strcmp(nombre, "c") || !strcmp(nombre, "libc")) {
#if defined(_WIN32)
        return intentar_cargar("msvcrt.dll");
#else
        manejador = intentar_cargar("libc.so.6");
        return manejador ? manejador : intentar_cargar("libc.so");
#endif
    }
    manejador = intentar_cargar(nombre);
    if (manejador) return manejador;
#if defined(_WIN32)
    /* zlib se llama zlib1.dll, sqlite3.dll, libcurl.dll... según el paquete. */
    if (!strchr(nombre, '.')) {
        static const char *const PATRONES[] = {
            "%s.dll", "lib%s.dll", "%s1.dll", "lib%s1.dll", "%slib.dll", "%slib1.dll",
        };
        for (size_t i = 0; i < sizeof PATRONES / sizeof PATRONES[0]; i++) {
            snprintf(ruta, sizeof ruta, PATRONES[i], nombre);
            manejador = intentar_cargar(ruta);
            if (manejador) return manejador;
        }
    }
    return NULL;
#else
    /* libz.so.1, libsqlite3.so.0, libcurl.so.4... el número es parte del nombre. */
    if (!strchr(nombre, '/')) {
        snprintf(ruta, sizeof ruta, "lib%s.so", nombre);
        manejador = intentar_cargar(ruta);
        if (manejador) return manejador;
        for (int version = 6; version >= 0; version--) {
            snprintf(ruta, sizeof ruta, "lib%s.so.%d", nombre, version);
            manejador = intentar_cargar(ruta);
            if (manejador) return manejador;
        }
    }
    return NULL;
#endif
}

static void *biblioteca_ffi(const char *nombre) {
    for (int i = 0; i < vm->n_bibliotecas_ffi; i++) {
        if (!strcmp(vm->bibliotecas_ffi[i].nombre, nombre)) return vm->bibliotecas_ffi[i].manejador;
    }
    void *manejador = abrir_biblioteca(nombre);
    if (!manejador) error_en(0, "no se pudo cargar la biblioteca '%s'", nombre);
    if (vm->n_bibliotecas_ffi < BIBLIOTECAS_MAX) {
        snprintf(vm->bibliotecas_ffi[vm->n_bibliotecas_ffi].nombre,
                 sizeof vm->bibliotecas_ffi[0].nombre, "%s", nombre);
        vm->bibliotecas_ffi[vm->n_bibliotecas_ffi].manejador = manejador;
        vm->n_bibliotecas_ffi += 1;
    }
    return manejador;
}

static void *simbolo_ffi(void *manejador, const char *simbolo, const char *biblioteca) {
#if defined(_WIN32)
    void *direccion = (void *)GetProcAddress((HMODULE)manejador, simbolo);
#else
    void *direccion = dlsym(manejador, simbolo);
#endif
    if (!direccion) error_en(0, "la biblioteca '%s' no exporta '%s'", biblioteca, simbolo);
    return direccion;
}

static Texto *texto_argumento(Valor v, const char *que) {
    if (v.etiqueta != T_OBJ || v.v.obj->tipo != O_TEXTO)
        error_en(0, "%s espera texto", que);
    return (Texto *)v.v.obj;
}

static Valor nuevo_puntero(void *direccion) {
    Puntero *p = (Puntero *)nuevo_objeto(sizeof(Puntero), O_PUNTERO);
    p->direccion = direccion;
    return de_objeto((Obj *)p);
}

/* Un tipo de la firma dentro de "entero,puntero,texto,numero,flotante". */
static int leer_tipo(const char **cursor, char *salida, size_t tamano) {
    const char *p = *cursor;
    if (!*p) return 0;
    size_t usado = 0;
    while (*p && *p != ',') {
        if (usado + 1 < tamano) salida[usado++] = *p;
        p += 1;
    }
    salida[usado] = '\0';
    if (*p == ',') p += 1;
    *cursor = p;
    return 1;
}

static int64_t argumento_entero(Valor v, const char *tipo, const char *funcion) {
    if (!strcmp(tipo, "entero")) {
        if (v.etiqueta != T_INT)
            error_en(0, "%s espera un entero en un argumento externo", funcion);
        return v.v.entero;
    }
    if (!strcmp(tipo, "booleano")) {
        if (v.etiqueta != T_BOOL)
            error_en(0, "%s espera un booleano en un argumento externo", funcion);
        return v.v.entero;
    }
    if (!strcmp(tipo, "texto")) return (int64_t)(intptr_t)texto_argumento(v, funcion)->datos;
    if (!strcmp(tipo, "puntero")) {
        if (v.etiqueta == T_NULO) return 0;
        if (v.etiqueta == T_OBJ && v.v.obj->tipo == O_PUNTERO)
            return (int64_t)(intptr_t)((Puntero *)v.v.obj)->direccion;
        error_en(0, "%s espera un puntero en un argumento externo", funcion);
    }
    error_en(0, "%s: el tipo '%s' no se puede pasar a una función externa", funcion, tipo);
    return 0;
}

static double argumento_decimal(Valor v, const char *tipo, const char *funcion) {
    if (!strcmp(tipo, "numero")) {
        if (v.etiqueta == T_DBL) return v.v.decimal;
        if (v.etiqueta == T_INT) return (double)v.v.entero;
        error_en(0, "%s espera un número en un argumento externo", funcion);
    }
    if (!strcmp(tipo, "flotante")) {
        if (v.etiqueta == T_DBL) return (float)v.v.decimal;
        if (v.etiqueta == T_INT) return (float)v.v.entero;
        error_en(0, "%s espera un flotante en un argumento externo", funcion);
    }
    error_en(0, "%s: el tipo '%s' no se puede pasar como decimal/flotante", funcion, tipo);
    return 0;
}

/* Tipos de función para llamada con ABI correcta.
 * Nota: sin libffi usamos firmas fijas; con libffi se generan dinámicamente. */
typedef int64_t (*FnEntera)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t);
typedef double (*FnDecimal)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t);

static Valor nativa_externo_llamar(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc < 4)
        error_en(0, "_externo_llamar espera biblioteca, símbolo, tipo de retorno y tipos");
    Texto *biblioteca = texto_argumento(args[0], "_externo_llamar");
    Texto *simbolo = texto_argumento(args[1], "_externo_llamar");
    Texto *retorno = texto_argumento(args[2], "_externo_llamar");
    Texto *tipos = texto_argumento(args[3], "_externo_llamar");
    int n_args = argc - 4;
    if (n_args > ARGS_EXTERNOS_MAX)
        error_en(0, "%s: una función externa admite como mucho %d argumentos",
                 simbolo->datos, ARGS_EXTERNOS_MAX);

    /* Clasificar argumentos: enteros/punteros vs decimales/flotantes */
    int64_t paso_int[ARGS_EXTERNOS_MAX] = {0};
    double paso_dbl[ARGS_EXTERNOS_MAX] = {0};
    int es_decimal_arg[ARGS_EXTERNOS_MAX] = {0};
    const char *cursor = tipos->datos;
    char tipo[32];
    for (int i = 0; i < n_args; i++) {
        if (!leer_tipo(&cursor, tipo, sizeof tipo))
            error_en(0, "%s: faltan tipos para sus argumentos", simbolo->datos);
        int es_dbl = (!strcmp(tipo, "numero") || !strcmp(tipo, "flotante"));
        es_decimal_arg[i] = es_dbl;
        if (es_dbl) {
            paso_dbl[i] = argumento_decimal(args[4 + i], tipo, simbolo->datos);
        } else {
            paso_int[i] = argumento_entero(args[4 + i], tipo, simbolo->datos);
        }
    }

    void *manejador = biblioteca_ffi(biblioteca->datos);
    void *direccion = simbolo_ffi(manejador, simbolo->datos, biblioteca->datos);
#ifdef JP_DEBUG_FFI
    fprintf(stderr, "[ffi] %s.%s n=%d tipos=%s ret=%s\n", biblioteca->datos,
            simbolo->datos, n_args, tipos->datos, retorno->datos);
    for (int i = 0; i < n_args; i++)
        fprintf(stderr, "[ffi]   arg%d = %s\n", i,
                es_decimal_arg[i] ? (char*)(intptr_t)paso_dbl[i] : (char*)(intptr_t)paso_int[i]);
    fflush(stderr);
#endif

    int es_decimal_ret = (!strcmp(retorno->datos, "numero") || !strcmp(retorno->datos, "flotante"));

    /* Llamada con ABI correcta para doubles/floats.
     * Sin libffi, usamos firmas específicas por cantidad de args decimales. */
    int64_t entero_resultado = 0;
    double decimal_resultado = 0;

    if (es_decimal_ret) {
        /* Retorno double/float: necesitamos firmas con args double */
        if (n_args == 0) {
            decimal_resultado = ((double(*)())direccion)();
        } else if (n_args == 1) {
            if (es_decimal_arg[0])
                decimal_resultado = ((double(*)(double))direccion)(paso_dbl[0]);
            else
                decimal_resultado = ((double(*)(int64_t))direccion)(paso_int[0]);
        } else if (n_args == 2) {
            if (es_decimal_arg[0] && es_decimal_arg[1])
                decimal_resultado = ((double(*)(double,double))direccion)(paso_dbl[0], paso_dbl[1]);
            else if (es_decimal_arg[0])
                decimal_resultado = ((double(*)(double,int64_t))direccion)(paso_dbl[0], paso_int[1]);
            else if (es_decimal_arg[1])
                decimal_resultado = ((double(*)(int64_t,double))direccion)(paso_int[0], paso_dbl[1]);
            else
                decimal_resultado = ((double(*)(int64_t,int64_t))direccion)(paso_int[0], paso_int[1]);
        } else if (n_args == 3) {
            if (es_decimal_arg[0] && es_decimal_arg[1] && es_decimal_arg[2])
                decimal_resultado = ((double(*)(double,double,double))direccion)(paso_dbl[0], paso_dbl[1], paso_dbl[2]);
            else if (es_decimal_arg[0] && es_decimal_arg[1])
                decimal_resultado = ((double(*)(double,double,int64_t))direccion)(paso_dbl[0], paso_dbl[1], paso_int[2]);
            else if (es_decimal_arg[0] && es_decimal_arg[2])
                decimal_resultado = ((double(*)(double,int64_t,double))direccion)(paso_dbl[0], paso_int[1], paso_dbl[2]);
            else if (es_decimal_arg[1] && es_decimal_arg[2])
                decimal_resultado = ((double(*)(int64_t,double,double))direccion)(paso_int[0], paso_dbl[1], paso_dbl[2]);
            else if (es_decimal_arg[0])
                decimal_resultado = ((double(*)(double,int64_t,int64_t))direccion)(paso_dbl[0], paso_int[1], paso_int[2]);
            else if (es_decimal_arg[1])
                decimal_resultado = ((double(*)(int64_t,double,int64_t))direccion)(paso_int[0], paso_dbl[1], paso_int[2]);
            else if (es_decimal_arg[2])
                decimal_resultado = ((double(*)(int64_t,int64_t,double))direccion)(paso_int[0], paso_int[1], paso_dbl[2]);
            else
                decimal_resultado = ((double(*)(int64_t,int64_t,int64_t))direccion)(paso_int[0], paso_int[1], paso_int[2]);
        } else if (n_args <= 6) {
            /* Para más args, usamos la firma completa con int64_t (pierde precisión en doubles) */
            typedef double (*FnDecimal6)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t);
            decimal_resultado = ((FnDecimal6)direccion)(paso_int[0], paso_int[1], paso_int[2], paso_int[3], paso_int[4], paso_int[5]);
        } else {
            error_en(0, "%s: demasiados argumentos para retorno decimal sin libffi", simbolo->datos);
        }
    } else {
        /* Retorno entero/puntero/texto/nulo/booleano */
        if (n_args == 0) {
            entero_resultado = ((int64_t(*)())direccion)();
        } else if (n_args == 1) {
            if (es_decimal_arg[0])
                entero_resultado = ((int64_t(*)(double))direccion)(paso_dbl[0]);
            else
                entero_resultado = ((int64_t(*)(int64_t))direccion)(paso_int[0]);
        } else if (n_args == 2) {
            if (es_decimal_arg[0] && es_decimal_arg[1])
                entero_resultado = ((int64_t(*)(double,double))direccion)(paso_dbl[0], paso_dbl[1]);
            else if (es_decimal_arg[0])
                entero_resultado = ((int64_t(*)(double,int64_t))direccion)(paso_dbl[0], paso_int[1]);
            else if (es_decimal_arg[1])
                entero_resultado = ((int64_t(*)(int64_t,double))direccion)(paso_int[0], paso_dbl[1]);
            else
                entero_resultado = ((int64_t(*)(int64_t,int64_t))direccion)(paso_int[0], paso_int[1]);
        } else if (n_args == 3) {
            if (es_decimal_arg[0] && es_decimal_arg[1] && es_decimal_arg[2])
                entero_resultado = ((int64_t(*)(double,double,double))direccion)(paso_dbl[0], paso_dbl[1], paso_dbl[2]);
            else if (es_decimal_arg[0] && es_decimal_arg[1])
                entero_resultado = ((int64_t(*)(double,double,int64_t))direccion)(paso_dbl[0], paso_dbl[1], paso_int[2]);
            else if (es_decimal_arg[0] && es_decimal_arg[2])
                entero_resultado = ((int64_t(*)(double,int64_t,double))direccion)(paso_dbl[0], paso_int[1], paso_dbl[2]);
            else if (es_decimal_arg[1] && es_decimal_arg[2])
                entero_resultado = ((int64_t(*)(int64_t,double,double))direccion)(paso_int[0], paso_dbl[1], paso_dbl[2]);
            else if (es_decimal_arg[0])
                entero_resultado = ((int64_t(*)(double,int64_t,int64_t))direccion)(paso_dbl[0], paso_int[1], paso_int[2]);
            else if (es_decimal_arg[1])
                entero_resultado = ((int64_t(*)(int64_t,double,int64_t))direccion)(paso_int[0], paso_dbl[1], paso_int[2]);
            else if (es_decimal_arg[2])
                entero_resultado = ((int64_t(*)(int64_t,int64_t,double))direccion)(paso_int[0], paso_int[1], paso_dbl[2]);
            else
                entero_resultado = ((int64_t(*)(int64_t,int64_t,int64_t))direccion)(paso_int[0], paso_int[1], paso_int[2]);
        } else {
            entero_resultado = ((FnEntera)direccion)(paso_int[0], paso_int[1], paso_int[2], paso_int[3], paso_int[4], paso_int[5]);
        }
    }

    const char *t = retorno->datos;
    if (!strcmp(t, "numero")) return de_decimal(decimal_resultado);
    if (!strcmp(t, "flotante")) return de_decimal((float)decimal_resultado);
    if (!strcmp(t, "nulo")) return de_nulo();
    if (!strcmp(t, "booleano")) return de_bool(entero_resultado != 0);
    if (!strcmp(t, "entero")) return de_entero(entero_resultado);
    if (!strcmp(t, "puntero")) return nuevo_puntero((void *)(intptr_t)entero_resultado);
    if (!strcmp(t, "texto")) {
        if (!entero_resultado) return de_nulo();
        return de_texto(nuevo_texto((const char *)(intptr_t)entero_resultado));
    }
    error_en(0, "%s: el tipo de retorno '%s' no se sabe convertir", simbolo->datos, t);
    return de_nulo();
}

/* ---- memoria para el FFI: punteros que JP puede reservar y leer ----
 *
 * Sin esto, una función de C que devuelve por puntero (sqlite3_open, zlib
 * compress) no se puede usar: no hay forma de reservar un hueco ni de leer lo
 * que C escribió en él.
 */

static void *direccion_puntero(Valor v, const char *nativa) {
    if (v.etiqueta == T_NULO) return NULL;
    if (v.etiqueta == T_OBJ && v.v.obj->tipo == O_PUNTERO)
        return ((Puntero *)v.v.obj)->direccion;
    error_en(0, "%s espera un puntero", nativa);
    return NULL;
}

static int64_t *hueco_entero(Valor p, const char *nativa) {
    int64_t *hueco = (int64_t *)direccion_puntero(p, nativa);
    if (!hueco) error_en(0, "%s sobre el puntero nulo", nativa);
    return hueco;
}

static Valor nativa_reservar(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc != 1) error_en(0, "reservar() espera 1 argumento: cuántos bytes");
    if (args[0].etiqueta != T_INT || args[0].v.entero <= 0)
        error_en(0, "reservar() espera un número de bytes mayor que 0");
    int64_t bytes = args[0].v.entero;
    void *memoria_reservada = malloc((size_t)bytes);
    if (!memoria_reservada) error_en(0, "reservar(%lld) sin memoria", (long long)bytes);
    memset(memoria_reservada, 0, (size_t)bytes);
    return nuevo_puntero(memoria_reservada);
}

static Valor nativa_liberar(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc != 1) error_en(0, "liberar() espera 1 argumento");
    free(direccion_puntero(args[0], "liberar()"));
    return de_nulo();
}

static Valor nativa_leer_entero(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc != 1) error_en(0, "leer_entero() espera 1 argumento");
    return de_entero(*hueco_entero(args[0], "leer_entero()"));
}

static Valor nativa_escribir_entero(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc != 2) error_en(0, "escribir_entero() espera 2 argumentos");
    if (args[1].etiqueta != T_INT) error_en(0, "escribir_entero() espera un entero");
    *hueco_entero(args[0], "escribir_entero()") = args[1].v.entero;
    return de_nulo();
}

static Valor nativa_leer_puntero(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc != 1) error_en(0, "leer_puntero() espera 1 argumento");
    return nuevo_puntero((void *)(intptr_t)*hueco_entero(args[0], "leer_puntero()"));
}

static Valor nativa_escribir_puntero(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc != 2) error_en(0, "escribir_puntero() espera 2 argumentos");
    *hueco_entero(args[0], "escribir_puntero()") =
        (int64_t)(intptr_t)direccion_puntero(args[1], "escribir_puntero()");
    return de_nulo();
}

static Valor nativa_leer_texto(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc != 1) error_en(0, "leer_texto() espera 1 argumento");
    const char *texto = (const char *)direccion_puntero(args[0], "leer_texto()");
    if (!texto) return de_nulo();
    return de_texto(nuevo_texto(texto));
}

static Valor nativa_zip(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc < 1) error_en(0, "zip() espera al menos un iterable");
    uint32_t largo = largo_recorrible(args[0], "zip");
    for (int j = 1; j < argc; j++) {
        uint32_t otro = largo_recorrible(args[j], "zip");
        if (otro < largo) largo = otro;
    }
    Lista *l = nueva_lista(largo ? largo : 1);
    for (uint32_t i = 0; i < largo; i++) {
        Lista *par = nueva_lista((uint32_t)argc);
        for (int j = 0; j < argc; j++) lista_agregar(par, elemento_recorrible(args[j], i));
        lista_agregar(l, de_lista(par));
    }
    return de_lista(l);
}

/* --- rebanadas: x[a:b:c] (la azúcar del parser llama a rebanada) --- */

/* Deja (desde, hasta) en índices válidos para un recorrido de 'largo'
 * elementos con este paso, como hace el corte de Python. */
static void ajustar_rebanada(int64_t *desde, int64_t *hasta, int64_t paso, int64_t largo) {
    if (paso > 0) {
        if (*desde < 0) *desde += largo;
        if (*hasta < 0) *hasta += largo;
        if (*desde < 0) *desde = 0;
        if (*desde > largo) *desde = largo;
        if (*hasta < 0) *hasta = 0;
        if (*hasta > largo) *hasta = largo;
    } else {
        if (*desde < 0) *desde += largo;
        if (*desde < -1) *desde = -1;
        if (*desde > largo - 1) *desde = largo - 1;
        if (*hasta < -1) *hasta += largo;
        if (*hasta < -1) *hasta = -1;
        if (*hasta > largo - 1) *hasta = largo - 1;
    }
}

static int64_t indice_de_rebanada(Valor v) {
    if (v.etiqueta != T_INT && v.etiqueta != T_DBL) error_en(0, "la rebanada espera números");
    return a_entero(v);
}

static Valor nativa_rebanada(VM *v, int argc, Valor *args) {
    (void)v;
    if (args[0].etiqueta != T_OBJ ||
        (args[0].v.obj->tipo != O_LISTA && args[0].v.obj->tipo != O_TEXTO))
        error_en(0, "la rebanada espera una lista o un texto");
    int es_texto = args[0].v.obj->tipo == O_TEXTO;
    Lista *l = es_texto ? NULL : (Lista *)args[0].v.obj;
    Texto *t = es_texto ? (Texto *)args[0].v.obj : NULL;
    int64_t largo = es_texto ? (int64_t)utf8_largo(t->datos, t->largo) : (int64_t)l->largo;

    int64_t paso = 1;
    if (args[3].etiqueta != T_NULO) {
        paso = indice_de_rebanada(args[3]);
        if (paso == 0) error_en(0, "la rebanada no puede tener paso 0");
    }
    int64_t desde = paso > 0 ? 0 : largo - 1;
    int64_t hasta = paso > 0 ? largo : -1;
    if (args[1].etiqueta != T_NULO) desde = indice_de_rebanada(args[1]);
    if (args[2].etiqueta != T_NULO) hasta = indice_de_rebanada(args[2]);
    ajustar_rebanada(&desde, &hasta, paso, largo);

    if (es_texto) {
        /* se arma en un búfer porque los caracteres ocupan varios bytes */
        Buffer b;
        b.datos = memoria((size_t)t->largo + 1);
        b.usado = 0;
        b.capacidad = (size_t)t->largo + 1;
        b.datos[0] = '\0';
        for (int64_t i = desde; paso > 0 ? i < hasta : i > hasta; i += paso) {
            uint32_t inicio = utf8_byte_de(t->datos, t->largo, (uint32_t)i);
            uint32_t ancho = utf8_ancho((unsigned char)t->datos[inicio]);
            if (b.usado + ancho + 1 > b.capacidad) {
                b.capacidad = (b.usado + ancho + 1) * 2;
                b.datos = realloc(b.datos, b.capacidad);
            }
            memcpy(b.datos + b.usado, t->datos + inicio, ancho);
            b.usado += ancho;
        }
        b.datos[b.usado] = '\0';
        Texto *resultado = nuevo_texto_largo(b.datos, (uint32_t)b.usado);
        free(b.datos);
        return de_texto(resultado);
    }
    Lista *salida = nueva_lista(8);
    for (int64_t i = desde; paso > 0 ? i < hasta : i > hasta; i += paso)
        lista_agregar(salida, l->elementos[i]);
    return de_lista(salida);
}

static Valor nativa_rango(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc < 1 || argc > 3) error_en(0, "rango() espera 1, 2 o 3 argumentos");
    int64_t inicio = 0, fin, paso = 1;
    if (argc == 1) {
        fin = a_entero_estricto(args[0], "rango");
    } else {
        inicio = a_entero_estricto(args[0], "rango");
        fin = a_entero_estricto(args[1], "rango");
    }
    if (argc == 3) paso = a_entero_estricto(args[2], "rango");
    if (paso == 0) error_en(0, "rango() espera un paso distinto de 0");
    Lista *l = nueva_lista(16);
    if (paso > 0) for (int64_t i = inicio; i < fin; i += paso) lista_agregar(l, de_entero(i));
    else for (int64_t i = inicio; i > fin; i += paso) lista_agregar(l, de_entero(i));
    return de_lista(l);
}

static Valor nativa_leer(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc > 0) {
        char texto[1024];
        texto_de(args[0], texto, sizeof(texto));
        fputs(texto, stdout);
        fflush(stdout);
    }
    char linea[4096];
    if (!fgets(linea, sizeof(linea), stdin))
        error_en(0, "leer() no recibió entrada (fin de archivo)");
    size_t largo = strlen(linea);
    while (largo && (linea[largo - 1] == '\n' || linea[largo - 1] == '\r')) linea[--largo] = '\0';
    return de_texto(nuevo_texto_largo(linea, (uint32_t)largo));
}

/* --------------------------------------------------------- la máquina */

static void definir_global(const char *nombre, Valor valor) {
    /* con módulos concatenados, varios espacios pueden nombrar la misma
     * nativa ('muestra' en el programa y en un módulo): se liga en todos */
    int hallada = 0;
    for (uint32_t i = 0; i < vm->n_globales; i++) {
        Texto *t = vm->globales[i].nombre;
        if (t && strcmp(t->datos, nombre) == 0) {
            vm->globales[i].valor = valor;
            vm->globales[i].definido = 1;
            hallada = 1;
        }
    }
    if (hallada) return;
    if (vm->n_globales < GLOBALES_MAX) {
        Global *g = &vm->globales[vm->n_globales++];
        g->nombre = nuevo_texto(nombre);
        g->valor = valor;
        g->definido = 1;
    }
}

static void instalar_anfitrion(Anfitrion *anfitrion) {
    Obj *objeto = nuevo_objeto(sizeof(Anfitrion), O_ANFITRION);
    objeto->tipo = O_ANFITRION;
    ((Anfitrion *)objeto)->nombre = anfitrion->nombre;
    ((Anfitrion *)objeto)->funcion = anfitrion->funcion;
    ((Anfitrion *)objeto)->contexto = anfitrion->contexto;
    ((Anfitrion *)objeto)->finalizador = anfitrion->finalizador;
    ((Anfitrion *)objeto)->activo = anfitrion->activo;
    definir_global(anfitrion->nombre, de_objeto(objeto));
}

static void instalar_nativa(const char *nombre, int8_t aridad, NativaPtr funcion) {
    Nativa *n = nuevo_objeto(sizeof(Nativa), O_NATIVA);
    n->nombre = nombre;
    n->aridad = aridad;
    n->funcion = funcion;
    if (vm->n_nativas_registradas < NATIVAS_MAX) {
        vm->nativas_por_nombre[vm->n_nativas_registradas] = n;
        vm->nombres_nativas[vm->n_nativas_registradas] = nombre;
        vm->n_nativas_registradas += 1;
    }
    definir_global(nombre, de_objeto((Obj *)n));
}

/*--------------------------------------------------------------- cargar */


static int cargar(const char *ruta, uint8_t **datos_salida, size_t *largo_salida) {
    FILE *archivo = fopen(ruta, "rb");
    if (!archivo) return 0;
    fseek(archivo, 0, SEEK_END);
    long largo = ftell(archivo);
    fseek(archivo, 0, SEEK_SET);
    uint8_t *datos = memoria((size_t)largo);
    if (fread(datos, 1, (size_t)largo, archivo) != (size_t)largo) {
        fclose(archivo);
        free(datos);
        return 0;
    }
    fclose(archivo);
    *datos_salida = datos;
    *largo_salida = (size_t)largo;
    return 1;
}

/* ----------------------------------------------------------- bytecode */

typedef struct { const uint8_t *datos; size_t largo; size_t pos; } LectorC;

static int leer_n(LectorC *l, size_t n, const uint8_t **salida) {
    if (n > l->largo - l->pos) return 0;
    *salida = l->datos + l->pos;
    l->pos += n;
    return 1;
}

static int leer_u32_c(LectorC *l, uint32_t *out) {
    const uint8_t *b;
    if (!leer_n(l, 4, &b)) return 0;
    *out = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    return 1;
}

static int leer_u64_c(LectorC *l, uint64_t *out) {
    const uint8_t *b;
    if (!leer_n(l, 8, &b)) return 0;
    uint64_t x = 0;
    for (int i = 7; i >= 0; i--) x = (x << 8) | b[i];
    *out = x;
    return 1;
}

static int leer_texto_c(LectorC *l, const uint8_t **datos, uint32_t *largo) {
    uint32_t n;
    if (!leer_u32_c(l, &n)) return 0;
    if (n > l->largo - l->pos) return 0;
    *datos = l->datos + l->pos;
    *largo = n;
    l->pos += n;
    return 1;
}

/* ------------------------------------------------- AOT por función (F8 paso 3)
 *
 * Porta jp/nativo.py al motor C: al cargar el blob, cada función cuyo cuerpo
 * califica (aritmética y comparaciones enteras, si/mientras/para simples,
 * llamadas directas a otras funciones AOT) se traduce a código de máquina
 * x86-64 y se ejecuta sin intérprete. Deopt: la frontera VM→nativo exige
 * argumentos enteros; cualquier desborde o valor inesperado devuelve un
 * centinela y la llamada se re-ejecuta en el intérprete. */

#define AOT_SENTINEL ((int64_t)0x8000000000000000LL)
/* centinela en modo flotante: NaN silencioso con carga 0x42, que divsd
 * jamás produce (el 0/0 de x86 emite la QNaN por defecto 0xFFF8...0000) */
#define AOT_SENT_F 0x7FF8000000000042ULL
#define AOT_SLOTS_MAX 400
#define AOT_PILA_MAX 256
#define AOT_ETQ_EPI 0xFFFFFFFFu

typedef int64_t (*AotFn)(int64_t, int64_t, int64_t);
typedef double (*AotFnD)(double, double, double);
static int aot_intento(VM *v, Funcion *f, int argc, Valor *args, Valor *salida);

typedef struct { uint8_t *d; size_t n, cap; int32_t *flag_rax; int umbral_temp; } AotBuf;
typedef struct { int32_t pos; uint32_t pc; } AotRama;      /* rama interna */
typedef struct { int32_t pos; uint32_t funcion; } AotLlamo; /* call rel32 */
typedef struct { int slot; int tag; } AotVal;               /* tag: 0 INT, 1 BOOL */

typedef struct {
    Funcion *f;
    AotBuf b;
    int32_t *etq;          /* offset nativo por pc (palabra), -1 = nada */
    uint8_t *es_rama;      /* 1 = pc destino de alguna rama */
    AotRama *ramas; int n_ramas, cap_ramas;
    AotLlamo *llams; int n_llams, cap_llams;
    AotVal pila[AOT_PILA_MAX];
    int profundidad;
    int n_temps;           /* slots temporales asignados */
    int32_t etq_okmod;     /* etiqueta interna del ajuste de MOD */
    int flotante;          /* 1 = modo flotante: todo son doubles */
    int ok;
    int32_t rax_disp;      /* disp cuyo valor está en rax (forwarding de cargas) */
} AotE;

#define AOT_RAX_NO INT32_MIN /* ninguna: rax no respalda ningún slot */

/* ---- emisor de bytes ---- */

static void aot_b1(AotBuf *b, uint8_t x);
static void aot_b4(AotBuf *b, int32_t v);
/* cualquier emisión primero materializa la tienda diferida de rax, salvo
 * mov_mr (que la crea) y mov_rm (que puede cancelarla) */
static void aot_p(AotBuf *b, const void *datos, size_t n) {
    if (b->flag_rax && *b->flag_rax != AOT_RAX_NO) {
        int32_t d = *b->flag_rax;
        *b->flag_rax = AOT_RAX_NO;
        aot_b1(b, 0x48); aot_b1(b, 0x89);   /* mov QWORD [rbp+d], rax */
        if (d >= -128 && d <= 127) {
            aot_b1(b, (uint8_t)((1 << 6) | (0 << 3) | 5)); aot_b1(b, (uint8_t)d);
        } else {
            aot_b1(b, (uint8_t)((2 << 6) | (0 << 3) | 5)); aot_b4(b, d);
        }
    }
    if (b->n + n > b->cap) {
        b->cap = (b->n + n) * 2 + 256;
        b->d = (uint8_t *)realloc(b->d, b->cap);
    }
    memcpy(b->d + b->n, datos, n);
    b->n += n;
}
static void aot_b1(AotBuf *b, uint8_t x) { aot_p(b, &x, 1); }
static void aot_b4(AotBuf *b, int32_t v) { aot_p(b, &v, 4); }
static void aot_b8(AotBuf *b, int64_t v) { aot_p(b, &v, 8); }

#define AOT_DISP(i) (-(8 * ((int)(i) + 2))) /* bajo el rbp y el r15 salvado */

static void aot_mov_rm(AotBuf *b, int reg, int disp) {   /* reg <- [rbp+disp] */
    if (b->flag_rax && *b->flag_rax == disp) {
        /* el valor ya está en rax y su tienda quedó pendiente: como este es
         * su único consumo, la tienda es muerta y se cancela */
        *b->flag_rax = AOT_RAX_NO;
        if (reg != 0) { aot_b1(b, 0x48); aot_b1(b, 0x89); aot_b1(b, (uint8_t)(0xC0 | reg)); }
        return;
    }
    aot_b1(b, 0x48); aot_b1(b, 0x8B);
    if (disp >= -128 && disp <= 127) {
        aot_b1(b, (uint8_t)((1 << 6) | ((reg & 7) << 3) | 5)); aot_b1(b, (uint8_t)disp);
    } else {
        aot_b1(b, (uint8_t)((2 << 6) | ((reg & 7) << 3) | 5)); aot_b4(b, disp);
    }
}
static void aot_mov_mr(AotBuf *b, int disp, int reg) {   /* [rbp+disp] <- reg */
    if (b->flag_rax && reg == 0) {
        int slot = (-disp) / 8 - 2;
        if (slot >= b->umbral_temp) { *b->flag_rax = disp; return; } /* temporal: tienda diferida */
        *b->flag_rax = disp; /* local: tienda inmediata + rax la respalda */
    }
    aot_b1(b, 0x48); aot_b1(b, 0x89);
    if (disp >= -128 && disp <= 127) {
        aot_b1(b, (uint8_t)((1 << 6) | ((reg & 7) << 3) | 5)); aot_b1(b, (uint8_t)disp);
    } else {
        aot_b1(b, (uint8_t)((2 << 6) | ((reg & 7) << 3) | 5)); aot_b4(b, disp);
    }
}
static void aot_mov_imm(AotBuf *b, int reg, int64_t v) {
    if (v >= -0x80000000LL && v < 0x80000000LL) {
        aot_b1(b, 0x48); aot_b1(b, 0xC7);
        aot_b1(b, (uint8_t)((3 << 6) | (reg & 7))); aot_b4(b, (int32_t)v);
    } else {
        aot_b1(b, 0x48); aot_b1(b, (uint8_t)(0xB8 | (reg & 7))); aot_b8(b, v);
    }
}
static void aot_arit_rm(AotBuf *b, int op, int reg, int disp) { /* add=03 sub=2B imul=0FAF */
    if (op == 0xFAF) { aot_b1(b, 0x48); aot_b1(b, 0x0F); aot_b1(b, 0xAF); }
    else { aot_b1(b, 0x48); aot_b1(b, (uint8_t)op); }
    if (disp >= -128 && disp <= 127)
        aot_b1(b, (uint8_t)((1 << 6) | ((reg & 7) << 3) | 5)), aot_b1(b, (uint8_t)disp);
    else
        aot_b1(b, (uint8_t)((2 << 6) | ((reg & 7) << 3) | 5)), aot_b4(b, disp);
}
static void aot_cmp_rm(AotBuf *b, int reg, int disp) {   /* cmp reg, [rbp+disp] */
    aot_b1(b, 0x48); aot_b1(b, 0x3B);
    if (disp >= -128 && disp <= 127)
        aot_b1(b, (uint8_t)((1 << 6) | ((reg & 7) << 3) | 5)), aot_b1(b, (uint8_t)disp);
    else
        aot_b1(b, (uint8_t)((2 << 6) | ((reg & 7) << 3) | 5)), aot_b4(b, disp);
}
static void aot_cmp_m0(AotBuf *b, int disp) {            /* cmp qword [rbp+disp], 0 */
    aot_b1(b, 0x48); aot_b1(b, 0x83);
    if (disp >= -128 && disp <= 127)
        aot_b1(b, (uint8_t)((1 << 6) | (7 << 3) | 5)), aot_b1(b, (uint8_t)disp);
    else
        aot_b1(b, (uint8_t)((2 << 6) | (7 << 3) | 5)), aot_b4(b, disp);
}
static void aot_neg(AotBuf *b) { aot_b1(b, 0x48); aot_b1(b, 0xF7); aot_b1(b, 0xD8); }
static void aot_cqo(AotBuf *b) { aot_b1(b, 0x48); aot_b1(b, 0x99); }
static void aot_idiv_m(AotBuf *b, int disp) {            /* idiv qword [rbp+disp] */
    aot_b1(b, 0x48); aot_b1(b, 0xF7);
    if (disp >= -128 && disp <= 127)
        aot_b1(b, (uint8_t)((1 << 6) | (7 << 3) | 5)), aot_b1(b, (uint8_t)disp);
    else
        aot_b1(b, (uint8_t)((2 << 6) | (7 << 3) | 5)), aot_b4(b, disp);
}
static void aot_test_rax(AotBuf *b) { aot_b1(b, 0x48); aot_b1(b, 0x85); aot_b1(b, 0xC0); }
static void aot_setcc(AotBuf *b, int cc) {
    aot_b1(b, 0x0F); aot_b1(b, (uint8_t)(0x90 | cc)); aot_b1(b, 0xC0);
    aot_b1(b, 0x0F); aot_b1(b, 0xB6); aot_b1(b, 0xC0);   /* movzx eax, al */
}
static void aot_mov_r8_r8(AotBuf *b, int dst, int src) { /* r8/r9 dst, rdx/rcx src */
    /* dst: 0 = r8, 1 = r9 ; src: 0 = rdx, 1 = rcx */
    aot_b1(b, 0x49); aot_b1(b, 0x89);
    aot_b1(b, (uint8_t)((3 << 6) | ((src ? 1 : 2) << 3) | (dst ? 1 : 0)));
}
static void aot_shr63(AotBuf *b, int r8o9) {
    aot_b1(b, 0x49); /* REX.W+B: r8 o r9 */
    aot_b1(b, 0xC1); aot_b1(b, (uint8_t)((3 << 6) | (5 << 3) | (r8o9 ? 1 : 0))); aot_b1(b, 63);
}
static void aot_add_rdx_rcx(AotBuf *b) { aot_b1(b, 0x48); aot_b1(b, 0x01); aot_b1(b, 0xCA); }

/* ---- SSE2 (modo flotante: los valores son doubles) ---- */

static void aot_movsd_xm(AotBuf *b, int xmm, int disp) {  /* xmm <- [rbp+disp] */
    aot_b1(b, 0xF2); aot_b1(b, 0x0F); aot_b1(b, 0x10);
    if (disp >= -128 && disp <= 127) {
        aot_b1(b, (uint8_t)((1 << 6) | ((xmm & 7) << 3) | 5)); aot_b1(b, (uint8_t)disp);
    } else {
        aot_b1(b, (uint8_t)((2 << 6) | ((xmm & 7) << 3) | 5)); aot_b4(b, disp);
    }
}
static void aot_movsd_mx(AotBuf *b, int disp, int xmm) {  /* [rbp+disp] <- xmm */
    aot_b1(b, 0xF2); aot_b1(b, 0x0F); aot_b1(b, 0x11);
    if (disp >= -128 && disp <= 127) {
        aot_b1(b, (uint8_t)((1 << 6) | ((xmm & 7) << 3) | 5)); aot_b1(b, (uint8_t)disp);
    } else {
        aot_b1(b, (uint8_t)((2 << 6) | ((xmm & 7) << 3) | 5)); aot_b4(b, disp);
    }
}
static void aot_arit_xm(AotBuf *b, int op, int xmm, int disp) { /* add=58 sub=5C mul=59 div=5E */
    aot_b1(b, 0xF2); aot_b1(b, 0x0F); aot_b1(b, (uint8_t)op);
    if (disp >= -128 && disp <= 127) {
        aot_b1(b, (uint8_t)((1 << 6) | ((xmm & 7) << 3) | 5)); aot_b1(b, (uint8_t)disp);
    } else {
        aot_b1(b, (uint8_t)((2 << 6) | ((xmm & 7) << 3) | 5)); aot_b4(b, disp);
    }
}
static void aot_ucomisd_xm(AotBuf *b, int xmm, int disp) { /* compara xmm con [rbp+disp] */
    aot_b1(b, 0x66); aot_b1(b, 0x0F); aot_b1(b, 0x2E);
    if (disp >= -128 && disp <= 127) {
        aot_b1(b, (uint8_t)((1 << 6) | ((xmm & 7) << 3) | 5)); aot_b1(b, (uint8_t)disp);
    } else {
        aot_b1(b, (uint8_t)((2 << 6) | ((xmm & 7) << 3) | 5)); aot_b4(b, disp);
    }
}
static void aot_pxor_x1(AotBuf *b) { aot_b1(b, 0x66); aot_b1(b, 0x0F); aot_b1(b, 0xEF); aot_b1(b, 0xC9); } /* pxor xmm1,xmm1 */
static void aot_movsd_x0_x1(AotBuf *b) { aot_b1(b, 0xF2); aot_b1(b, 0x0F); aot_b1(b, 0x11); aot_b1(b, 0xC1); } /* xmm1 <- xmm0 */
static void aot_cvt_si2sd(AotBuf *b) { aot_b1(b, 0xF2); aot_b1(b, 0x48); aot_b1(b, 0x0F); aot_b1(b, 0x2A); aot_b1(b, 0xC0); } /* xmm0 = (double)eax */
static void aot_movq_x_rax(AotBuf *b) { aot_b1(b, 0x66); aot_b1(b, 0x48); aot_b1(b, 0x0F); aot_b1(b, 0x7E); aot_b1(b, 0xC0); } /* rax = bits de xmm0 */
static void aot_movq_x_r15(AotBuf *b) { aot_b1(b, 0x66); aot_b1(b, 0x49); aot_b1(b, 0x0F); aot_b1(b, 0x6E); aot_b1(b, 0xC7); } /* xmm0 = bits de r15 */
static void aot_ucomisd_x0x1(AotBuf *b) { aot_b1(b, 0x66); aot_b1(b, 0x0F); aot_b1(b, 0x2E); aot_b1(b, 0xC1); } /* ucomisd xmm0,xmm1 */
/* prim en modo flotante: xmm0 <- double constante (vía rax, sin pool) */
static void aot_carga_dbl(AotBuf *b, uint64_t bits) {
    aot_b1(b, 0x48); aot_b1(b, 0xB8); aot_b8(b, (int64_t)bits); /* movabs rax, bits */
    aot_b1(b, 0x66); aot_b1(b, 0x48); aot_b1(b, 0x0F); aot_b1(b, 0x6E); aot_b1(b, 0xC0); /* movq xmm0, rax */
}

/* ---- por función: ramas, pila, emisión ---- */

static void aot_rama(AotE *e, int cc, uint32_t pc_obj) {
    int32_t pos = (int32_t)e->b.n;
    if (cc >= 0) { aot_b1(&e->b, 0x0F); aot_b1(&e->b, (uint8_t)(0x80 | cc)); }
    else aot_b1(&e->b, 0xE9);
    aot_b4(&e->b, 0);
    if (e->n_ramas == e->cap_ramas) {
        e->cap_ramas = e->cap_ramas ? e->cap_ramas * 2 : 32;
        e->ramas = (AotRama *)realloc(e->ramas, sizeof(AotRama) * e->cap_ramas);
    }
    e->ramas[e->n_ramas].pos = pos + (cc >= 0 ? 2 : 1);
    e->ramas[e->n_ramas].pc = pc_obj;
    e->n_ramas++;
}
static void aot_llamo(AotE *e, uint32_t fdx) {
    int32_t pos = (int32_t)e->b.n;
    aot_b1(&e->b, 0xE8); aot_b4(&e->b, 0);
    if (e->n_llams == e->cap_llams) {
        e->cap_llams = e->cap_llams ? e->cap_llams * 2 : 8;
        e->llams = (AotLlamo *)realloc(e->llams, sizeof(AotLlamo) * e->cap_llams);
    }
    e->llams[e->n_llams].pos = pos + 1;
    e->llams[e->n_llams].funcion = fdx;
    e->n_llams++;
}

#define AOT_ETQ_SENT 0xFFFFFFFEu
#define AOT_ETQ_OKMOD 0xFFFFFFFDu

static void aot_nuevo_imm(AotE *e, int64_t v) {
    int slot = e->f->n_slots + e->n_temps++;
    aot_mov_imm(&e->b, 0, v);
    aot_mov_mr(&e->b, AOT_DISP(slot), 0);
    e->pila[e->profundidad].slot = slot;
    e->pila[e->profundidad].tag = 0;
    e->profundidad++;
}
/* el valor ya está en prim (rax o xmm0): respaldarlo a un slot nuevo */
static void aot_copiar_f(AotE *e, int tag) {
    int slot = e->f->n_slots + e->n_temps++;
    if (e->flotante) aot_movsd_mx(&e->b, AOT_DISP(slot), 0);
    else aot_mov_mr(&e->b, AOT_DISP(slot), 0);
    e->pila[e->profundidad].slot = slot;
    e->pila[e->profundidad].tag = tag;
    e->profundidad++;
}

/* tamaños en palabras (opcode + operandos) */
static const uint8_t AOT_TAM[86] = {
    /* 0-6 */    1,3,3,2,1,1,1,
    /* 7-15 */   2,2,2,2,2,2,2,2,2,
    /* 16-17 */  1,1,
    /* 18-31 */  1,1,1,1,1,1,1,1,1,1,1,1,1,1,
    /* 32-35 */  2,2,2,2,
    /* 36-37 */  2,2,
    /* 38-39 */  1,1,
    /* 40-41 */  2,2,
    /* 42-43 */  1,1,
    /* 44-45 */  2,2,
    /* 46-48 */  2,4,4,
    /* 49-50 */  1,1,
    /* 51-55 */  2,2,1,2,2,
    /* 56 */     0,   /* CREAR_CLASE: longitud variable, descalifica */
    /* 57 */     2,
    /* 58 */     3,
    /* 59-60 */  5,6,
    /* 61 */     2,
    /* 62-64 */  3,4,2,
    /* 65-69 */  2,1,1,1,2,
    /* 70-79 */  3,2,2,2,2,2,2,1,1,3,
    /* 80-85 */  4,4,4,4,4,4
};

/* emite la instrucción en pc; devuelve palabras consumidas o 0 = descalifica */
static int aot_instr_2(AotE *e, VM *v, int32_t *mapa_glob, uint8_t *tag_local, int op, uint32_t pc);
static int aot_instr(AotE *e, VM *v, int32_t *mapa_glob, uint8_t *tag_local, uint32_t pc) {
    Funcion *f = e->f;
    if (f->n_slots + e->n_temps >= AOT_SLOTS_MAX) return 0;
    uint32_t w = f->codigo[pc];
    int op = (int)(w & 0xFF);
    switch (op) {
    case 1: { /* CONST_I */
        int64_t val = (int64_t)(((uint64_t)f->codigo[pc + 1]) | ((uint64_t)f->codigo[pc + 2] << 32));
        if (e->flotante) {
            int slot = f->n_slots + e->n_temps++;
            union { uint64_t bits; double d; } cv; cv.d = (double)val;
            aot_carga_dbl(&e->b, cv.bits);
            aot_movsd_mx(&e->b, AOT_DISP(slot), 0);
            e->pila[e->profundidad].slot = slot; e->pila[e->profundidad].tag = 0;
            e->profundidad++;
        } else {
            aot_nuevo_imm(e, val);
        }
        return 3;
    }
    case 2: { /* CONST_D: solo en modo flotante */
        if (!e->flotante) return 0;
        uint64_t bits = (uint64_t)f->codigo[pc + 1] | ((uint64_t)f->codigo[pc + 2] << 32);
        int slot = f->n_slots + e->n_temps++;
        aot_carga_dbl(&e->b, bits);
        aot_movsd_mx(&e->b, AOT_DISP(slot), 0);
        e->pila[e->profundidad].slot = slot; e->pila[e->profundidad].tag = 0;
        e->profundidad++;
        return 3;
    }
    case 7: case 77: { /* GET_LOCAL / estrecho */
        uint32_t slot = op == 77 ? (w >> 8) : f->codigo[pc + 1];
        if (slot >= f->n_slots) return 0;
        if (e->flotante) aot_movsd_xm(&e->b, 0, AOT_DISP((int)slot));
        else aot_mov_rm(&e->b, 0, AOT_DISP((int)slot));
        aot_copiar_f(e, tag_local[slot] & 1);
        return op == 77 ? 1 : 2;
    }
    default:
        return aot_instr_2(e, v, mapa_glob, tag_local, op, pc);
    }
}

static int aot_instr_3(AotE *e, VM *v, int32_t *mapa_glob, uint8_t *tag_local, int op, uint32_t pc);
static int aot_instr_2(AotE *e, VM *v, int32_t *mapa_glob, uint8_t *tag_local, int op, uint32_t pc) {
    Funcion *f = e->f;
    switch (op) {
    case 8: case 78: { /* SET_LOCAL / estrecho */
        uint32_t slot = op == 78 ? (f->codigo[pc] >> 8) : f->codigo[pc + 1];
        if (slot >= f->n_slots || e->profundidad < 1) return 0;
        AotVal val = e->pila[--e->profundidad];
        if ((tag_local[slot] & 2) && (int)(tag_local[slot] & 1) != val.tag) return 0;
        tag_local[slot] = (uint8_t)(2 | val.tag);
        if (e->flotante) {
            aot_movsd_xm(&e->b, 0, AOT_DISP(val.slot));
            aot_movsd_mx(&e->b, AOT_DISP((int)slot), 0);
        } else {
            aot_mov_rm(&e->b, 0, AOT_DISP(val.slot));
            aot_mov_mr(&e->b, AOT_DISP((int)slot), 0);
        }
        return op == 78 ? 1 : 2;
    }
    case 16: /* POP */
        if (e->profundidad < 1) return 0;
        e->profundidad--;
        return 1;
    case 17: { /* DUP: el slot pasa a tener dos consumidores */
        if (e->profundidad < 1 || e->profundidad >= AOT_PILA_MAX) return 0;
        uint8_t cero = 0;
        aot_p(&e->b, &cero, 0); /* materializa la tienda diferida */
        e->pila[e->profundidad] = e->pila[e->profundidad - 1];
        e->profundidad++;
        return 1;
    }
    case 18: case 19: case 20: { /* SUMA RESTA MULT */
        if (e->profundidad < 2) return 0;
        AotVal b = e->pila[--e->profundidad], a = e->pila[--e->profundidad];
        if (b.tag || a.tag) return 0;
        int slot = f->n_slots + e->n_temps++;
        if (e->flotante) { /* sin desborde en doubles */
            aot_movsd_xm(&e->b, 0, AOT_DISP(a.slot));
            if (op == 18) aot_arit_xm(&e->b, 0x58, 0, AOT_DISP(b.slot));
            else if (op == 19) aot_arit_xm(&e->b, 0x5C, 0, AOT_DISP(b.slot));
            else aot_arit_xm(&e->b, 0x59, 0, AOT_DISP(b.slot));
            aot_movsd_mx(&e->b, AOT_DISP(slot), 0);
        } else if ((op == 18 || op == 20) && /* + y * conmutan */
                   e->b.flag_rax && *e->b.flag_rax == AOT_DISP(b.slot)) {
            /* b ya está en rax (lo dejó la tienda previa): operar sin recargar */
            aot_arit_rm(&e->b, op == 18 ? 0x03 : 0xFAF, 0, AOT_DISP(a.slot));
            aot_rama(e, 0, AOT_ETQ_SENT); /* jo */
            aot_mov_mr(&e->b, AOT_DISP(slot), 0);
        } else {
            aot_mov_rm(&e->b, 0, AOT_DISP(a.slot));
            if (op == 18) aot_arit_rm(&e->b, 0x03, 0, AOT_DISP(b.slot));
            else if (op == 19) aot_arit_rm(&e->b, 0x2B, 0, AOT_DISP(b.slot));
            else aot_arit_rm(&e->b, 0xFAF, 0, AOT_DISP(b.slot));
            aot_rama(e, 0, AOT_ETQ_SENT); /* jo */
            aot_mov_mr(&e->b, AOT_DISP(slot), 0);
        }
        e->pila[e->profundidad].slot = slot; e->pila[e->profundidad].tag = 0;
        e->profundidad++;
        return 1;
    }
    case 21: { /* DIV: solo modo flotante; el cero desvía al intérprete */
        if (!e->flotante || e->profundidad < 2) return 0;
        AotVal b = e->pila[--e->profundidad], a = e->pila[--e->profundidad];
        if (b.tag || a.tag) return 0;
        aot_pxor_x1(&e->b);                       /* xmm1 = 0.0 */
        aot_ucomisd_xm(&e->b, 1, AOT_DISP(b.slot));
        aot_rama(e, 4, AOT_ETQ_SENT);             /* divisor 0.0 (o NaN) -> intérprete */
        aot_movsd_xm(&e->b, 0, AOT_DISP(a.slot));
        aot_arit_xm(&e->b, 0x5E, 0, AOT_DISP(b.slot));
        int slot = f->n_slots + e->n_temps++;
        aot_movsd_mx(&e->b, AOT_DISP(slot), 0);
        e->pila[e->profundidad].slot = slot; e->pila[e->profundidad].tag = 0;
        e->profundidad++;
        return 1;
    }
    case 22: { /* MOD: resto con el signo del divisor, como la VM */
        if (e->flotante) return 0; /* '%' no va en modo flotante (como nativo.py) */
        if (e->profundidad < 2) return 0;
        AotVal b = e->pila[--e->profundidad], a = e->pila[--e->profundidad];
        if (b.tag || a.tag) return 0;
        aot_mov_rm(&e->b, 0, AOT_DISP(a.slot));
        aot_cqo(&e->b);
        aot_cmp_m0(&e->b, AOT_DISP(b.slot));
        aot_rama(e, 4, AOT_ETQ_SENT); /* je: módulo por cero -> intérprete */
        aot_idiv_m(&e->b, AOT_DISP(b.slot));
        aot_mov_rm(&e->b, 1, AOT_DISP(b.slot)); /* rcx = divisor */
        aot_b1(&e->b, 0x48); aot_b1(&e->b, 0x85); aot_b1(&e->b, 0xD2); /* test rdx,rdx */
        aot_rama(e, 4, AOT_ETQ_OKMOD);
        aot_mov_r8_r8(&e->b, 0, 0);            /* r8 = rdx */
        aot_shr63(&e->b, 0);                   /* signo del resto */
        aot_mov_r8_r8(&e->b, 1, 1);            /* r9 = rcx */
        aot_shr63(&e->b, 1);                   /* signo del divisor */
        aot_b1(&e->b, 0x45); aot_b1(&e->b, 0x39); aot_b1(&e->b, 0xC8); /* cmp r8d,r9d */
        aot_rama(e, 4, AOT_ETQ_OKMOD);
        aot_add_rdx_rcx(&e->b);
        e->etq_okmod = (int32_t)e->b.n;
        aot_b1(&e->b, 0x48); aot_b1(&e->b, 0x89); aot_b1(&e->b, 0xD0); /* mov rax,rdx */
        int slot = f->n_slots + e->n_temps++;
        aot_mov_mr(&e->b, AOT_DISP(slot), 0);
        e->pila[e->profundidad].slot = slot; e->pila[e->profundidad].tag = 0;
        e->profundidad++;
        return 1;
    }
    default:
        return aot_instr_3(e, v, mapa_glob, tag_local, op, pc);
    }
}

static int aot_instr_3(AotE *e, VM *v, int32_t *mapa_glob, uint8_t *tag_local, int op, uint32_t pc) {
    Funcion *f = e->f;
    switch (op) {
    case 24: { /* NEG */
        if (e->profundidad < 1) return 0;
        AotVal a = e->pila[--e->profundidad];
        if (a.tag) return 0;
        int slot = f->n_slots + e->n_temps++;
        if (e->flotante) {
            aot_movsd_xm(&e->b, 0, AOT_DISP(a.slot));   /* xmm0 = valor */
            aot_movsd_x0_x1(&e->b);                     /* xmm1 = valor */
            aot_carga_dbl(&e->b, 0xBFF0000000000000ULL); /* xmm0 = -1.0 */
            aot_b1(&e->b, 0xF2); aot_b1(&e->b, 0x0F); aot_b1(&e->b, 0x59); aot_b1(&e->b, 0xC1); /* mulsd xmm0,xmm1 */
            aot_movsd_mx(&e->b, AOT_DISP(slot), 0);
        } else {
            aot_mov_rm(&e->b, 0, AOT_DISP(a.slot));
            aot_neg(&e->b);
            aot_mov_mr(&e->b, AOT_DISP(slot), 0);
        }        e->pila[e->profundidad].slot = slot; e->pila[e->profundidad].tag = 0;
        e->profundidad++;
        return 1;
    }
    case 25: { /* NO: en JP solo nulo y falso son falsos; un entero es verdadero */
        if (e->profundidad < 1) return 0;
        AotVal a = e->pila[--e->profundidad];
        if (!a.tag) { aot_nuevo_imm(e, 0); return 1; } /* no entero = falso */
        if (e->flotante) {
            aot_movsd_xm(&e->b, 0, AOT_DISP(a.slot));
            aot_pxor_x1(&e->b);              /* xmm1 = 0.0 */
            aot_ucomisd_x0x1(&e->b);         /* valor vs 0.0 */
            aot_setcc(&e->b, 4); /* sete */
            aot_cvt_si2sd(&e->b);            /* 0.0 / 1.0 */
        } else {
            aot_mov_rm(&e->b, 0, AOT_DISP(a.slot));
            aot_test_rax(&e->b);
            aot_setcc(&e->b, 4); /* sete */
        }
        int slot = f->n_slots + e->n_temps++;
        if (e->flotante) aot_movsd_mx(&e->b, AOT_DISP(slot), 0);
        else aot_mov_mr(&e->b, AOT_DISP(slot), 0);
        e->pila[e->profundidad].slot = slot; e->pila[e->profundidad].tag = 1;
        e->profundidad++;
        return 1;
    }
    case 26: case 27: case 28: case 29: case 30: case 31: {
        static const int ccx[6] = {4, 5, 0xC, 0xF, 0xE, 0xD};
        if (e->profundidad < 2) return 0;
        AotVal b = e->pila[--e->profundidad], a = e->pila[--e->profundidad];
        if (b.tag || a.tag) return 0;
        int slot = f->n_slots + e->n_temps++;
        if (e->flotante) {
            aot_movsd_xm(&e->b, 0, AOT_DISP(a.slot));
            aot_ucomisd_xm(&e->b, 0, AOT_DISP(b.slot));
            aot_setcc(&e->b, ccx[op - 26]);
            aot_cvt_si2sd(&e->b);
            aot_movsd_mx(&e->b, AOT_DISP(slot), 0);
        } else {
            aot_mov_rm(&e->b, 0, AOT_DISP(a.slot));
            aot_cmp_rm(&e->b, 0, AOT_DISP(b.slot));
            aot_setcc(&e->b, ccx[op - 26]);
            aot_mov_mr(&e->b, AOT_DISP(slot), 0);
        }
        e->pila[e->profundidad].slot = slot; e->pila[e->profundidad].tag = 1;
        e->profundidad++;
        return 1;
    }
    case 70: { /* LOCAL_MENOS_CONST: u32 slot, i32 c */
        if (e->flotante) return 0;
        uint32_t slot = f->codigo[pc + 1];
        if (slot >= f->n_slots) return 0;
        aot_mov_rm(&e->b, 0, AOT_DISP((int)slot));
        int32_t cst = (int32_t)f->codigo[pc + 2];
        aot_b1(&e->b, 0x48); aot_b1(&e->b, 0x81); aot_b1(&e->b, (uint8_t)((3 << 6) | (5 << 3)));
        aot_b4(&e->b, cst); /* sub rax, imm32 */
        aot_rama(e, 0, AOT_ETQ_SENT); /* jo */
        int slot2 = f->n_slots + e->n_temps++;
        aot_mov_mr(&e->b, AOT_DISP(slot2), 0);
        e->pila[e->profundidad].slot = slot2; e->pila[e->profundidad].tag = 0;
        e->profundidad++;
        return 3;
    }
    case 71: case 72: case 73: case 74: case 75: case 76: {
        /* superinstrucciones: compara y salta si el resultado es falso */
        static const int jccx[6] = {5, 4, 0xD, 0xE, 0xF, 0xC};
        if (e->profundidad < 2) return 0;
        AotVal b = e->pila[--e->profundidad], a = e->pila[--e->profundidad];
        if (b.tag || a.tag) return 0;
        int32_t rel = (int32_t)f->codigo[pc + 1];
        if (e->flotante) {
            aot_movsd_xm(&e->b, 0, AOT_DISP(a.slot));
            aot_ucomisd_xm(&e->b, 0, AOT_DISP(b.slot));
        } else {
            aot_mov_rm(&e->b, 0, AOT_DISP(a.slot));
            aot_cmp_rm(&e->b, 0, AOT_DISP(b.slot));
        }
        aot_rama(e, jccx[op - 71], pc + 2 + (uint32_t)rel);
        return 2;
    }
    case 32: { /* SALTO */
        int32_t rel = (int32_t)f->codigo[pc + 1];
        aot_rama(e, -1, pc + 2 + (uint32_t)rel);
        return 2;
    }
    case 33: { /* SALTO_FALSO: un entero es siempre verdadero */
        if (e->profundidad < 1) return 0;
        AotVal a = e->pila[--e->profundidad];
        int32_t rel = (int32_t)f->codigo[pc + 1];
        if (!a.tag) return 2; /* nunca salta (un número es verdadero) */
        if (e->flotante) {
            aot_movsd_xm(&e->b, 0, AOT_DISP(a.slot));
            aot_pxor_x1(&e->b);
            aot_ucomisd_x0x1(&e->b);
        }
        aot_rama(e, 4, pc + 2 + (uint32_t)rel);
        return 2;
    }
    case 34: case 35: { /* SALTO_*_MANTENER */
        if (e->profundidad < 1) return 0;
        int32_t rel = (int32_t)f->codigo[pc + 1];
        uint32_t destino = pc + 2 + (uint32_t)rel;
        if (!e->pila[e->profundidad - 1].tag) {
            /* número: siempre verdadero */
            if (op == 35) aot_rama(e, -1, destino);
            return 2;
        }
        if (e->flotante) {
            aot_movsd_xm(&e->b, 0, AOT_DISP(e->pila[e->profundidad - 1].slot));
            aot_pxor_x1(&e->b);
            aot_ucomisd_x0x1(&e->b);
        }
        aot_rama(e, op == 34 ? 4 : 5, destino);
        return 2;
    }
    case 38: { /* RETORNAR */
        if (e->profundidad < 1) return 0;
        AotVal a = e->pila[--e->profundidad];
        if (a.tag) return 0; /* devolver bool rompería la paridad */
        if (e->flotante) aot_movsd_xm(&e->b, 0, AOT_DISP(a.slot));
        else aot_mov_rm(&e->b, 0, AOT_DISP(a.slot));
        aot_rama(e, -1, AOT_ETQ_EPI);
        return 1;
    }
    case 49: /* EXPR_SENT */
        if (e->profundidad < 1) return 0;
        e->profundidad--;
        return 1;
    case 79: { /* LLAMAR_DIRECTO */
        uint32_t rel = f->codigo[pc + 1], argc = f->codigo[pc + 2];
        int32_t gidx = (int32_t)(f->gbase + rel);
        if (gidx < 0 || (uint32_t)gidx >= v->n_globales) return 0;
        int32_t fdx = mapa_glob[gidx];
        if (fdx < 0) return 0;
        Funcion *callee = &v->funciones[fdx];
        if (callee->aridad != argc) return 0;
        if (e->profundidad < (int)argc) return 0;
        static const int regs[3] = {7, 6, 2}; /* rdi rsi rdx */
        static const int xregs[3] = {0, 1, 2}; /* xmm0 xmm1 xmm2 */
        for (uint32_t i = 0; i < argc; i++) {
            AotVal a = e->pila[e->profundidad - (int)argc + (int)i];
            if (a.tag) return 0;
            if (e->flotante) aot_movsd_xm(&e->b, xregs[i], AOT_DISP(a.slot));
            else aot_mov_rm(&e->b, regs[i], AOT_DISP(a.slot));
        }
        e->profundidad -= (int)argc;
        aot_llamo(e, (uint32_t)fdx);
        int slot = f->n_slots + e->n_temps++;
        if (e->flotante) {
            /* ¿centinela flotante? (bits de xmm0 == r15) */
            aot_movq_x_rax(&e->b);
            aot_b1(&e->b, 0x4C); aot_b1(&e->b, 0x39); aot_b1(&e->b, 0xF8); /* cmp rax,r15 */
            aot_rama(e, 4, AOT_ETQ_SENT);
            aot_movsd_mx(&e->b, AOT_DISP(slot), 0);
        } else {
            /* ¿centinela de desborde (rax == r15)? */
            aot_b1(&e->b, 0x4C); aot_b1(&e->b, 0x39); aot_b1(&e->b, 0xF8); /* cmp rax,r15 */
            aot_rama(e, 4, AOT_ETQ_SENT);
            aot_mov_mr(&e->b, AOT_DISP(slot), 0);
        }
        e->pila[e->profundidad].slot = slot; e->pila[e->profundidad].tag = 0;
        e->profundidad++;
        return 3;
    }
    case 80: case 81: case 82: case 83: case 84: case 85: {
        /* local cmp const, salta: solo modo entero y con el slot sabido int */
        if (e->flotante) return 0;
        uint32_t slot = f->codigo[pc + 1];
        if (slot >= f->n_slots) return 0;
        if (!(slot < f->aridad || ((tag_local[slot] & 2) && !(tag_local[slot] & 1))))
            return 0; /* podría no ser un entero: al intérprete */
        int32_t cst = (int32_t)f->codigo[pc + 2];
        int32_t rel = (int32_t)f->codigo[pc + 3];
        static const int jccx_lc[6] = {5, 4, 0xD, 0xE, 0xF, 0xC}; /* salta si falso */
        aot_b1(&e->b, 0x48); aot_b1(&e->b, 0x81);
        aot_b1(&e->b, 0xBD);                 /* cmp qword [rbp+disp], imm32 */
        aot_b4(&e->b, AOT_DISP((int)slot));
        aot_b4(&e->b, cst);
        aot_rama(e, jccx_lc[op - 80], pc + 4 + (uint32_t)rel);
        return 4;
    }
    default:
        (void)tag_local;
        return 0;
    }
}

/* ---- calificación y compilación ---- */

typedef struct {
    uint8_t *alcanzado;   /* pc alcanzable */
    uint8_t *es_rama;     /* pc destino de rama e inicio de instrucción */
    uint32_t *lista;      /* pcs alcanzables en orden de emisión */
    int n_lista;
    struct { uint32_t pc; uint32_t gidx; uint32_t argc; } *sitios;
    int n_sitios;
    int califica;
} AotScan;

static int aot_tam_instr(Funcion *f, uint32_t pc) {
    uint32_t w = f->codigo[pc];
    int op = (int)(w & 0xFF);
    if (op >= 86) return 0;
    return AOT_TAM[op];
}

static int op_apoyo(int op, int flotante) {
    if (flotante) {
        switch (op) {
        case 1: case 2: /* CONST_I / CONST_D */
        case 7: case 77: case 8: case 78: case 16: case 17:
        case 18: case 19: case 20: case 21: /* DIV sí; MOD no */
        case 24: case 25:
        case 26: case 27: case 28: case 29: case 30: case 31:
        case 32: case 33: case 34: case 35: case 38: case 49: case 79:
        case 71: case 72: case 73: case 74: case 75: case 76:
            return 1;
        }
        return 0;
    }
    switch (op) {
    case 1: case 7: case 77: case 8: case 78: case 16: case 17:
    case 18: case 19: case 20: case 22: case 24: case 25:
    case 26: case 27: case 28: case 29: case 30: case 31:
    case 32: case 33: case 34: case 35: case 38: case 49: case 79:
    case 70: case 71: case 72: case 73: case 74: case 75: case 76:
    case 80: case 81: case 82: case 83: case 84: case 85:
        return 1;
    }
    return 0;
}

/* ¿alguna función usa '/' o un literal decimal? Un solo modo por programa,
 * como _necesita_flotante de jp/nativo.py */
static int aot_necesita_flotante(VM *v) {
    for (uint32_t i = 0; i < v->total_funciones; i++) {
        Funcion *f = &v->funciones[i];
        for (uint32_t pc = 0; pc + 2 < f->largo_codigo;) {
            int tam = aot_tam_instr(f, pc);
            if (!tam) break;
            int op = (int)(f->codigo[pc] & 0xFF);
            if (op == 21 || op == 2) return 1; /* DIV o CONST_D */
            pc += (uint32_t)tam;
        }
    }
    return 0;
}

static void aot_escanear(Funcion *f, AotScan *s, int flotante) {
    uint32_t L = f->largo_codigo;
    s->alcanzado = (uint8_t *)calloc(L ? L : 1, 1);
    s->es_rama = (uint8_t *)calloc(L ? L : 1, 1);
    s->lista = (uint32_t *)malloc(sizeof(uint32_t) * (L ? L : 1));
    s->n_lista = 0;
    s->sitios = NULL;
    s->n_sitios = 0;
    s->califica = 1;
    if (!s->alcanzado || !s->es_rama || !s->lista) { s->califica = 0; return; }
    uint32_t *pend = (uint32_t *)malloc(sizeof(uint32_t) * (2 * (size_t)L + 1));
    int np = 0;
    if (!pend) { s->califica = 0; return; }
    /* inicio de instrucciones */
    for (uint32_t pc = 0; pc < L;) {
        s->es_rama[pc] |= 1;
        int tam = aot_tam_instr(f, pc);
        if (!tam || pc + (uint32_t)tam > L) { s->califica = 0; free(pend); return; }
        pc += (uint32_t)tam;
    }
    pend[np++] = 0;
    while (np) {
        uint32_t pc = pend[--np];
        if (s->alcanzado[pc] & 1) continue;
        s->alcanzado[pc] |= 1;
        s->lista[s->n_lista++] = pc;
        int op = (int)(f->codigo[pc] & 0xFF);
        if (op == 38 || op == 39 || op == 50) continue; /* RETORNAR / NULO / FIN */
        if (op == 32 || op == 33 || op == 34 || op == 35 ||
            (op >= 71 && op <= 76)) {
            int32_t rel = (int32_t)f->codigo[pc + 1];
            uint32_t destino = pc + 2 + (uint32_t)rel;
            if (destino >= L || !(s->es_rama[destino] & 1)) { s->califica = 0; break; }
            s->es_rama[destino] |= 2;
            if (!(s->alcanzado[destino] & 1)) pend[np++] = destino;
        }
        if (op >= 80 && op <= 85) { /* local cmp const, salta: rel en pc+3 */
            int32_t rel = (int32_t)f->codigo[pc + 3];
            uint32_t destino = pc + 4 + (uint32_t)rel;
            if (destino >= L || !(s->es_rama[destino] & 1)) { s->califica = 0; break; }
            s->es_rama[destino] |= 2;
            if (!(s->alcanzado[destino] & 1)) pend[np++] = destino;
        }
        if (op == 79) {
            s->sitios = (void *)realloc(s->sitios, sizeof(*s->sitios) * (s->n_sitios + 1));
            if (!s->sitios) { s->califica = 0; break; }
            s->sitios[s->n_sitios].pc = pc;
            s->sitios[s->n_sitios].gidx = f->gbase + f->codigo[pc + 1];
            s->sitios[s->n_sitios].argc = f->codigo[pc + 2];
            s->n_sitios++;
        }
        uint32_t sig = pc + (uint32_t)aot_tam_instr(f, pc);
        if (sig < L && !(s->alcanzado[sig] & 1)) pend[np++] = sig;
    }
    free(pend);
    if (s->califica)
        for (int i = 0; i < s->n_lista; i++) {
            int op = (int)(f->codigo[s->lista[i]] & 0xFF);
            if (!op_apoyo(op, flotante)) { s->califica = 0; break; }
        }
}

/* ¿a qué función se liga cada global? CIERRE + DECL_GLOBAL contiguos y un
 * único escritor en todo el programa. */
static int32_t *aot_mapa_globales(VM *v) {
    int32_t *mapa = (int32_t *)malloc(sizeof(int32_t) * (v->n_globales ? v->n_globales : 1));
    int32_t *escrituras = (int32_t *)calloc(v->n_globales ? v->n_globales : 1, sizeof(int32_t));
    if (!mapa || !escrituras) { free(mapa); free(escrituras); return NULL; }
    for (uint32_t g = 0; g < v->n_globales; g++) mapa[g] = -1;
    for (uint32_t i = 0; i < v->total_funciones; i++) {
        Funcion *f = &v->funciones[i];
        for (uint32_t pc = 0; pc + 1 < f->largo_codigo;) {
            int tam = aot_tam_instr(f, pc);
            if (!tam) break;
            int op = (int)(f->codigo[pc] & 0xFF);
            if (op == 12 || op == 13) {
                uint32_t gidx = f->gbase + f->codigo[pc + 1];
                if (gidx < v->n_globales) escrituras[gidx]++;
            }
            pc += (uint32_t)tam;
        }
    }
    for (uint32_t i = 0; i < v->total_funciones; i++) {
        Funcion *f = &v->funciones[i];
        for (uint32_t pc = 0; pc + 3 < f->largo_codigo;) {
            int tam = aot_tam_instr(f, pc);
            if (!tam) break;
            int op = (int)(f->codigo[pc] & 0xFF);
            if (op == 44 && (int)(f->codigo[pc + 2] & 0xFF) == 13 &&
                escrituras[f->gbase + f->codigo[pc + 3]] == 1) {
                uint32_t gidx = f->gbase + f->codigo[pc + 3];
                if (gidx < v->n_globales) mapa[gidx] = (int32_t)f->codigo[pc + 1];
            }
            pc += (uint32_t)tam;
        }
    }
    free(escrituras);
    return mapa;
}

static void aot_preparar(VM *v) {
    /* libera la página de una carga anterior */
    if (v->codigo_aot) {
        munmap(v->codigo_aot, v->largo_aot);
        v->codigo_aot = NULL;
        v->largo_aot = 0;
    }
    if (v->total_funciones == 0 || v->n_globales == 0) return;
    int flotante = aot_necesita_flotante(v);
    for (uint32_t i = 0; i < v->total_funciones; i++) {
        v->funciones[i].nativo = NULL;
        v->funciones[i].nativo_flotante = 0;
    }

    AotScan *scans = (AotScan *)calloc(v->total_funciones, sizeof(AotScan));
    if (!scans) return;
    for (uint32_t i = 0; i < v->total_funciones; i++)
        aot_escanear(&v->funciones[i], &scans[i], flotante);

    int32_t *mapa = aot_mapa_globales(v);
    if (!mapa) goto fin_scan;

    /* punto fijo: una función que llama a otra no calificada tampoco califica */
    int cambio = 1;
    while (cambio) {
        cambio = 0;
        for (uint32_t i = 0; i < v->total_funciones && cambio == 0; i++) {
            if (!scans[i].califica) continue;
            Funcion *f = &v->funciones[i];
            for (int k = 0; k < scans[i].n_sitios; k++) {
                uint32_t gidx = scans[i].sitios[k].gidx;
                int32_t fdx = (gidx < v->n_globales) ? mapa[gidx] : -1;
                if (fdx < 0 || fdx >= (int32_t)v->total_funciones ||
                    !scans[fdx].califica ||
                    v->funciones[fdx].aridad != scans[i].sitios[k].argc) {
                    scans[i].califica = 0;
                    cambio = 1;
                    break;
                }
            }
            (void)f;
        }
    }

    /* emisión: cada función a su propio buffer, luego se concatenan */
    AotBuf total = {0};
    size_t *bases = (size_t *)calloc(v->total_funciones, sizeof(size_t));
    typedef struct { AotLlamo *v; int n; size_t base; } Pend;
    Pend *pends = (Pend *)calloc(v->total_funciones, sizeof(Pend));
    uint8_t *hecha = (uint8_t *)calloc(v->total_funciones, 1);
    if (!bases || !pends || !hecha) { free(bases); free(pends); free(hecha); free(mapa); goto fin_scan; }
    for (uint32_t i = 0; i < v->total_funciones; i++) {
        if (!scans[i].califica) continue;
        Funcion *f = &v->funciones[i];
        AotE e;
        memset(&e, 0, sizeof e);
        e.f = f;
        e.rax_disp = AOT_RAX_NO;
        e.b.flag_rax = &e.rax_disp;
        e.b.umbral_temp = (int)f->n_slots;
        e.ok = 1;
        e.etq_okmod = -1;
        e.flotante = flotante;
        int32_t *etq = (int32_t *)malloc(sizeof(int32_t) * (f->largo_codigo ? f->largo_codigo : 1));
        uint8_t *tag_local = (uint8_t *)calloc(f->n_slots ? f->n_slots : 1, 1);
        if (!etq || !tag_local) { free(etq); free(tag_local); free(e.b.d); continue; }
        for (uint32_t pc = 0; pc < f->largo_codigo; pc++) etq[pc] = -1;
        /* prólogo */
        aot_b1(&e.b, 0x55);                               /* push rbp */
        aot_b1(&e.b, 0x48); aot_b1(&e.b, 0x89); aot_b1(&e.b, 0xE5);
        aot_b1(&e.b, 0x41); aot_b1(&e.b, 0x57);           /* push r15 */
        aot_b1(&e.b, 0x49); aot_b1(&e.b, 0xBF);           /* movabs r15, centinela */
        if (flotante) aot_b8(&e.b, (int64_t)AOT_SENT_F);
        else aot_b8(&e.b, AOT_SENTINEL);
        static const int regs_arg[3] = {7, 6, 2};         /* rdi rsi rdx */
        static const int xregs_arg[3] = {0, 1, 2};        /* xmm0 xmm1 xmm2 */
        for (uint32_t a2 = 0; a2 < f->aridad && a2 < 3; a2++) {
            if (flotante) aot_movsd_mx(&e.b, AOT_DISP((int)a2), xregs_arg[a2]);
            else aot_mov_mr(&e.b, AOT_DISP((int)a2), regs_arg[a2]);
        }
        aot_b1(&e.b, 0x48); aot_b1(&e.b, 0x81); aot_b1(&e.b, 0xEC); /* sub rsp, imm32 */
        aot_b4(&e.b, 8 * AOT_SLOTS_MAX + 16);
        if (f->aridad < f->n_slots) {
            aot_b1(&e.b, 0x31); aot_b1(&e.b, 0xC0);       /* xor eax, eax */
            for (uint32_t s2 = f->aridad; s2 < f->n_slots; s2++)
                aot_mov_mr(&e.b, AOT_DISP((int)s2), 0);
        }
        /* cuerpo (solo instrucciones alcanzables) */
        for (int k = 0; k < scans[i].n_lista && e.ok; k++) {
            uint32_t pc = scans[i].lista[k];
            if (scans[i].es_rama[pc] & 2) {
                if (e.profundidad != 0) { e.ok = 0; break; } /* valor cruza una rama */
                { uint8_t cero = 0; aot_p(&e.b, &cero, 0); } /* materializa la tienda diferida */
                etq[pc] = (int32_t)e.b.n;
            }
            if (!aot_instr(&e, v, mapa, tag_local, pc)) { e.ok = 0; break; }
        }
        if (e.ok) {
            int32_t etq_sent = (int32_t)e.b.n;
            if (flotante) aot_movq_x_r15(&e.b); /* xmm0 = centinela */
            else { aot_b1(&e.b, 0x4C); aot_b1(&e.b, 0x89); aot_b1(&e.b, 0xF8); } /* mov rax,r15 */
            int32_t etq_ep = (int32_t)e.b.n;
            aot_b1(&e.b, 0x48); aot_b1(&e.b, 0x81); aot_b1(&e.b, 0xC4); /* add rsp */
            aot_b4(&e.b, 8 * AOT_SLOTS_MAX + 16);
            aot_b1(&e.b, 0x41); aot_b1(&e.b, 0x5F);       /* pop r15 */
            aot_b1(&e.b, 0x5D); aot_b1(&e.b, 0xC3);       /* pop rbp; ret */
            for (int r2 = 0; r2 < e.n_ramas && e.ok; r2++) {
                int32_t objetivo;
                uint32_t pc2 = e.ramas[r2].pc;
                if (pc2 == AOT_ETQ_SENT) objetivo = etq_sent;
                else if (pc2 == AOT_ETQ_EPI) objetivo = etq_ep;
                else if (pc2 == AOT_ETQ_OKMOD) objetivo = e.etq_okmod;
                else objetivo = etq[pc2];
                if (objetivo < 0) { e.ok = 0; break; }
                int32_t rel = objetivo - (e.ramas[r2].pos + 4);
                memcpy(e.b.d + e.ramas[r2].pos, &rel, 4);
            }
        }
        if (e.ok) {
            hecha[i] = 1;
            while (total.n % 8) aot_b1(&total, 0x90);
            bases[i] = total.n;
            aot_p(&total, e.b.d, e.b.n);
            pends[i].v = e.llams;
            pends[i].n = e.n_llams;
            pends[i].base = bases[i];
            e.llams = NULL;
        }
        free(etq);
        free(tag_local);
        free(e.b.d);
        free(e.ramas);
        free(e.llams);
    }
    /* llamadas entre funciones: rel32 con las bases finales */
    for (uint32_t i = 0; i < v->total_funciones; i++) {
        if (!pends[i].v) continue;
        for (int l2 = 0; l2 < pends[i].n; l2++) {
            int32_t pos = (int32_t)(pends[i].base + pends[i].v[l2].pos);
            int32_t rel = (int32_t)bases[pends[i].v[l2].funcion] - (pos + 4);
            memcpy(total.d + pos, &rel, 4);
            v->funciones[pends[i].v[l2].funcion].nativo = NULL; /* se asigna abajo */
        }
    }
    /* página ejecutable */
    if (total.n > 0) {
        size_t pagina = (total.n + 4095) & ~(size_t)4095;
        void *cod = mmap(NULL, pagina, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (cod != MAP_FAILED) {
            memcpy(cod, total.d, total.n);
            v->codigo_aot = (uint8_t *)cod;
            v->largo_aot = pagina;
            for (uint32_t i = 0; i < v->total_funciones; i++)
                if (hecha[i]) {
                    v->funciones[i].nativo = v->codigo_aot + bases[i];
                    v->funciones[i].nativo_flotante = flotante;
                }

        }
    }
    free(total.d);
    for (uint32_t i = 0; i < v->total_funciones; i++) free(pends[i].v);
    free(pends);
    free(hecha);
    free(bases);
    free(mapa);
fin_scan:
    for (uint32_t i = 0; i < v->total_funciones; i++) {
        free(scans[i].alcanzado);
        free(scans[i].es_rama);
        free(scans[i].lista);
        free(scans[i].sitios);
    }
    free(scans);
}

static JP_Status preparar_programa(uint8_t *blob, size_t largo) {
    if (largo < 24 || memcmp(blob, "JPB1", 4) != 0) {
        snprintf(vm->error, sizeof(vm->error), "el archivo no es bytecode de JP (.jpb)");
        vm->linea_error = 0; vm->error_activo = 1; vm->ultimo_status = JP_ERROR_STATE;
        return JP_ERROR_STATE;
    }
    size_t pos = 4;
    uint32_t version = leer_u32(blob + pos); pos += 4;
    uint32_t n_fun = leer_u32(blob + pos); pos += 4;
    uint32_t n_cadenas = leer_u32(blob + pos); pos += 4;
    uint32_t n_globales = leer_u32(blob + pos); pos += 4;
    pos += 4;
    if (version != 1 && version != 2 && version != 3 && version != 4 && version != 5) {
        snprintf(vm->error, sizeof(vm->error), "versión de bytecode no soportada: %u", version);
        vm->linea_error = 0; vm->error_activo = 1; vm->ultimo_status = JP_ERROR_UNSUPPORTED;
        return JP_ERROR_UNSUPPORTED;
    }

    vm->cadenas = memoria(sizeof(Texto *) * (n_cadenas ? n_cadenas : 1));
    vm->n_cadenas = n_cadenas;
    for (uint32_t i = 0; i < n_cadenas; i++) {
        uint32_t largo_texto = leer_u32(blob + pos); pos += 4;
        vm->cadenas[i] = nuevo_texto_largo((char *)blob + pos, largo_texto);
        pos += largo_texto;
    }

    vm->n_globales = n_globales < GLOBALES_MAX ? n_globales : GLOBALES_MAX;
    llamada_directo_limpiar();  /* el programa anterior invalida la caché */
    for (uint32_t i = 0; i < n_globales; i++) {
        uint32_t indice = leer_u32(blob + pos); pos += 4;
        if (i < GLOBALES_MAX) {
            vm->globales[i].nombre = vm->cadenas[indice];
            vm->globales[i].valor = de_nulo();
            vm->globales[i].definido = 0;
        }
    }

    vm->total_funciones = n_fun;
    vm->funciones = vm->funciones_deblob = memoria(sizeof(Funcion) * (n_fun ? n_fun : 1));
    for (uint32_t i = 0; i < n_fun; i++) {
        Funcion *f = &vm->funciones[i];
        uint32_t nombre_idx = leer_u32(blob + pos); pos += 4;
        f->indice = i;
        f->nativo = NULL;
        f->nativo_flotante = 0;
        f->nombre = vm->cadenas[nombre_idx];
        f->aridad = leer_u32(blob + pos); pos += 4;
        f->modulo = version >= 2 ? leer_u32(blob + pos) : 0;
        if (version >= 2) pos += 4;
        f->gbase = 0;
        f->n_slots = leer_u32(blob + pos); pos += 4;
        f->flags_celda = memoria(f->n_slots ? f->n_slots : 1);
        memcpy(f->flags_celda, blob + pos, f->n_slots); pos += f->n_slots;
        f->es_generador = version >= 3 ? blob[pos] : 0;
        if (version >= 3) pos += 1;
        f->n_upvalues = leer_u32(blob + pos); pos += 4;
        f->upvalues = memoria(sizeof(DescUpvalue) * (f->n_upvalues ? f->n_upvalues : 1));
        for (uint32_t u = 0; u < f->n_upvalues; u++) {
            f->upvalues[u].es_local = blob[pos]; pos += 1;
            f->upvalues[u].indice = leer_u32(blob + pos); pos += 4;
        }
        f->n_const_i = leer_u32(blob + pos); pos += 4;
        f->const_i = memoria(sizeof(int64_t) * (f->n_const_i ? f->n_const_i : 1));
        for (uint32_t c = 0; c < f->n_const_i; c++) { f->const_i[c] = (int64_t)leer_u64(blob + pos); pos += 8; }
        f->n_const_d = leer_u32(blob + pos); pos += 4;
        f->const_d = memoria(sizeof(double) * (f->n_const_d ? f->n_const_d : 1));
        for (uint32_t c = 0; c < f->n_const_d; c++) {
            uint64_t bits = leer_u64(blob + pos); pos += 8;
            memcpy(&f->const_d[c], &bits, 8);
        }
        f->n_const_s = leer_u32(blob + pos); pos += 4;
        f->const_s = memoria(sizeof(Texto *) * (f->n_const_s ? f->n_const_s : 1));
        for (uint32_t c = 0; c < f->n_const_s; c++) {
            uint32_t indice = leer_u32(blob + pos); pos += 4;
            f->const_s[c] = vm->cadenas[indice];
        }
        f->largo_codigo = leer_u32(blob + pos); pos += 4;
        f->codigo = memoria(sizeof(uint32_t) * (f->largo_codigo ? f->largo_codigo : 1));
        /* el bytecode son palabras de 32 bits little-endian (máquinas x86-64/ARM64) */
        memcpy(f->codigo, blob + pos, sizeof(uint32_t) * f->largo_codigo);
        pos += sizeof(uint32_t) * f->largo_codigo;
        f->n_lineas = leer_u32(blob + pos); pos += 4;
        f->lineas = memoria(sizeof(uint32_t) * 2 * (f->n_lineas ? f->n_lineas : 1));
        for (uint32_t c = 0; c < f->n_lineas; c++) {
            f->lineas[c * 2] = leer_u32(blob + pos); pos += 4;
            f->lineas[c * 2 + 1] = leer_u32(blob + pos); pos += 4;
        }
    }

    if (version >= 2) {
        /* tabla de módulos (lo que trae cada 'importar') */
        uint32_t n_mod = leer_u32(blob + pos); pos += 4;
        vm->modulos = memoria(sizeof(ModuloC) * (n_mod ? n_mod : 1));
        vm->n_modulos = n_mod;
        for (uint32_t i = 0; i < n_mod; i++) {
            ModuloC *m = &vm->modulos[i];
            pos += 4; /* el nombre, solo informativo */
            m->funcion = leer_u32(blob + pos); pos += 4;
            m->gbase = leer_u32(blob + pos); pos += 4;
            m->n_exp = leer_u32(blob + pos); pos += 4;
            m->exp_nombres = memoria(sizeof(Texto *) * (m->n_exp ? m->n_exp : 1));
            m->exp_gidx = memoria(sizeof(uint32_t) * (m->n_exp ? m->n_exp : 1));
            for (uint32_t e = 0; e < m->n_exp; e++) {
                m->exp_nombres[e] = vm->cadenas[leer_u32(blob + pos)]; pos += 4;
                m->exp_gidx[e] = leer_u32(blob + pos); pos += 4;
            }
            uint32_t largo_f = leer_u32(blob + pos); pos += 4;
            m->fuente = memoria(largo_f + 1);
            memcpy(m->fuente, blob + pos, largo_f);
            m->fuente[largo_f] = '\0';
            m->largo_fuente = largo_f;
            pos += largo_f;
            m->cache = de_nulo();
            m->ejecutado = 0;
        }
        for (uint32_t i = 0; i < vm->total_funciones; i++)
            vm->funciones[i].gbase = vm->modulos[vm->funciones[i].modulo].gbase;
    }

    if (pos + 4 <= largo) {
        uint32_t largo_fuente = leer_u32(blob + pos); pos += 4;
        if (pos + largo_fuente <= largo) {
            vm->fuente = memoria(largo_fuente + 1);
            memcpy(vm->fuente, blob + pos, largo_fuente);
            vm->fuente[largo_fuente] = '\0';
            vm->largo_fuente = largo_fuente;
        }
    }
    aot_preparar(vm);
    return JP_OK;
}
/* fuente del módulo al que pertenece la función del marco actual:
 * los errores de un módulo importado deben enseñar SU línea, no la
 * del programa que lo trajo */
static const char *fuente_actual(uint32_t *largo) {
    if (vm->marco && vm->marco->funcion && vm->n_modulos > 0) {
        uint32_t m = vm->marco->funcion->modulo;
        if (m < vm->n_modulos && vm->modulos[m].fuente) {
            *largo = vm->modulos[m].largo_fuente;
            return vm->modulos[m].fuente;
        }
    }
    *largo = vm->largo_fuente;
    return vm->fuente;
}

/* línea de la instrucción en la función actual */
static uint32_t linea_de(uint32_t pc) {
    Funcion *f = vm->marco->funcion;
    uint32_t mejor = 0;
    for (uint32_t i = 0; i < f->n_lineas; i++) {
        if (f->lineas[i * 2] <= pc) mejor = f->lineas[i * 2 + 1];
        else break;
    }
    return mejor;
}

static void imprimir_linea_fuente(uint32_t numero) {
    uint32_t largo = 0;
    const char *fuente = fuente_actual(&largo);
    if (!fuente || numero == 0) return;
    uint32_t inicio = 0, actual = 1;
    while (inicio < largo && actual < numero) {
        if (fuente[inicio] == '\n') actual++;
        inicio++;
    }
    if (actual != numero) return;
    uint32_t fin = inicio;
    while (fin < largo && fuente[fin] != '\n') fin++;
    /* el oráculo (jp/vm.py) lanza sus errores de ejecución sin columna:
       siempre imprime "columna 0" y el puntero en la primera columna. */
    if (fin > inicio && fuente[fin - 1] == '\r') fin--;
    printf("    --> línea %u, columna 0\n", numero);
    printf(" %4u | %.*s\n", numero, (int)(fin - inicio), fuente + inicio);
    printf("      | ^\n");
}

/* ------------------------------------------- orden superior
 * mapear, filtrar, reducir, para_cada y ordenar: las mismas de jp/red.py y
 * jp/interprete.py, pero llamando a funciones de JP desde C.
 *
 * Para llamar a un valor hay que reentrar al bucle con un marco nuevo; el
 * bucle vuelve cuando ese marco se cierra (vm->piso_marco). Todo lo que tiene
 * que sobrevivir a una llamada (una lista a medio construir, un acumulador) se
 * deja en la pila del VM, que es raíz del recolector. */

static void bucle(uint32_t pc_inicio);   /* adelante: lo reentran las nativas */
static void bucle_interno(uint32_t pc_inicio);
static Valor llamar_valor(Valor callee, int argc, Valor *args);
static int valor_menor(Valor a, Valor b);

/* Copia de la secuencia (como _secuencia() en Python): lista, texto,
 * diccionario (sus claves) o número (1..n). La copia es inalcanzable desde JP,
 * así que el programa no puede cambiarla mientras se itera. */
static Lista *secuencia_para(Valor v, const char *nombre) {
    if (v.etiqueta == T_OBJ && v.v.obj->tipo == O_LISTA) {
        Lista *original = (Lista *)v.v.obj;
        Lista *copia = nueva_lista(original->largo);
        for (uint32_t i = 0; i < original->largo; i++) lista_agregar(copia, original->elementos[i]);
        return copia;
    }
    if (v.etiqueta == T_OBJ && v.v.obj->tipo == O_TEXTO) {
        Texto *texto = (Texto *)v.v.obj;
        Lista *copia = nueva_lista(8);
        *vm->sp++ = v; /* apoyados en la pila: raíz del GC (texto y copia) */
        *vm->sp++ = de_lista(copia);
        uint32_t i = 0;
        while (i < texto->largo) {
            uint32_t inicio = i;
            i += 1;
            while (i < texto->largo && ((unsigned char)texto->datos[i] & 0xC0) == 0x80) i += 1;
            lista_agregar(copia, de_texto(nuevo_texto_largo(texto->datos + inicio, i - inicio)));
        }
        vm->sp -= 2;
        return copia;
    }
    if (v.etiqueta == T_OBJ && v.v.obj->tipo == O_DICTO) {
        Dicto *d = (Dicto *)v.v.obj;
        Lista *copia = nueva_lista(d->largo);
        for (uint32_t i = 0; i < d->largo; i++) lista_agregar(copia, de_texto(d->entradas[i].clave));
        return copia;
    }
    if (v.etiqueta == T_INT || v.etiqueta == T_DBL) {
        int64_t hasta = v.etiqueta == T_INT ? v.v.entero : (int64_t)v.v.decimal;
        Lista *copia = nueva_lista(8);
        for (int64_t i = 1; i <= hasta; i++) lista_agregar(copia, de_entero(i));
        return copia;
    }
    char texto[256];
    texto_de(v, texto, sizeof(texto));
    error_en(0, "%s() espera lista, texto, diccionario o número, no '%s'", nombre, texto);
    return NULL;
}

static const char *tipo_python(Valor v) {
    switch (v.etiqueta) {
        case T_NULO: return "NoneType";
        case T_BOOL: return "bool";
        case T_INT: return "int";
        case T_DBL: return "float";
        default: break;
    }
    switch (v.v.obj->tipo) {
        case O_TEXTO: return "str";
        case O_LISTA: return "list";
        case O_DICTO: return "dict";
        case O_NATIVA: return "FuncionNativa";
        default: return "Cierre";
    }
}

/* a < b con las reglas de Python (y su mismo mensaje si no se puede comparar) */
static int valor_menor(Valor a, Valor b) {
    int a_num = a.etiqueta == T_INT || a.etiqueta == T_DBL;
    int b_num = b.etiqueta == T_INT || b.etiqueta == T_DBL;
    if (a_num && b_num) {
        if (a.etiqueta == T_INT && b.etiqueta == T_INT) return a.v.entero < b.v.entero;
        double x = a.etiqueta == T_INT ? (double)a.v.entero : a.v.decimal;
        double y = b.etiqueta == T_INT ? (double)b.v.entero : b.v.decimal;
        return x < y;
    }
    int a_txt = a.etiqueta == T_OBJ && a.v.obj->tipo == O_TEXTO;
    int b_txt = b.etiqueta == T_OBJ && b.v.obj->tipo == O_TEXTO;
    if (a_txt && b_txt) {
        Texto *ta = (Texto *)a.v.obj, *tb = (Texto *)b.v.obj;
        uint32_t minimo = ta->largo < tb->largo ? ta->largo : tb->largo;
        int comparacion = memcmp(ta->datos, tb->datos, minimo);
        if (comparacion != 0) return comparacion < 0;
        return ta->largo < tb->largo;
    }
    int a_lista = a.etiqueta == T_OBJ && a.v.obj->tipo == O_LISTA;
    int b_lista = b.etiqueta == T_OBJ && b.v.obj->tipo == O_LISTA;
    if (a_lista && b_lista) {
        Lista *la = (Lista *)a.v.obj, *lb = (Lista *)b.v.obj;
        uint32_t minimo = la->largo < lb->largo ? la->largo : lb->largo;
        for (uint32_t i = 0; i < minimo; i++) {
            if (valor_menor(la->elementos[i], lb->elementos[i])) return 1;
            if (valor_menor(lb->elementos[i], la->elementos[i])) return 0;
        }
        return la->largo < lb->largo;
    }
    error_en(0, "ordenar() no puede comparar esos valores: '<' not supported between "
                "instances of '%s' and '%s'", tipo_python(a), tipo_python(b));
    return 0;
}

/* Valor temporal prestado a un callback anfitrión: no se enlaza a la lista de
 * handles, porque el callback no lo libera. */
static JP_Value *handle_borrado(JP_VM *v, Valor valor) {
    JP_Value *h = (JP_Value *)malloc(sizeof(JP_Value));
    if (!h) { jp_saltar_error(v); }
    h->vm = v;
    h->valor = valor;
    h->siguiente = NULL;
    return h;
}

static Valor llamar_anfitrion(Anfitrion *anfitrion, int argc, Valor *args) {
    JP_Value **argv = (JP_Value **)malloc(sizeof(JP_Value *) * (argc > 0 ? (size_t)argc : 1));
    for (int i = 0; i < argc; i++) argv[i] = handle_borrado(vm, args[i]);
    JP_Value *resultado = NULL;
    JP_Status estado = anfitrion->funcion(vm, argc, argv, &resultado, anfitrion->contexto);
    for (int i = 0; i < argc; i++) free(argv[i]);
    free(argv);
    Valor valor = de_nulo();
    if (resultado) {
        valor = resultado->valor;
        jp_value_release(vm, resultado);
    }
    if (estado != JP_OK || vm->error_activo) {
        jp_value_release(vm, resultado);
        error_en((int)vm->linea_error, "%s", vm->error);
        valor = de_nulo();
    }
    return valor;
}

/* Llamar a un valor de JP (función, cierre, ligada, anfitriona o nativa) desde una nativa. */
static Valor llamar_valor(Valor callee, int argc, Valor *args) {
    if (callee.etiqueta == T_OBJ && callee.v.obj->tipo == O_LIGADA) {
        Ligada *lig = (Ligada *)callee.v.obj;
        Nativa *nativa = nativa_por_nombre(lig->nombre);
        if (!nativa)
            error_en(0, "no existe el método '%.*s'",
                     (int)lig->nombre->largo, lig->nombre->datos);
        Valor *guardado = vm->sp;
        *vm->sp++ = callee;                              /* el callee va primero */
        *vm->sp++ = lig->receptor;                       /* y el receptor, de primer argumento */
        for (int i = 0; i < argc; i++) *vm->sp++ = args[i];
        int total = argc + 1;
        if (nativa->aridad >= 0 && nativa->aridad != (int8_t)total)
            error_en(0, "%s() espera %d argumento(s), recibió %d",
                     nativa->nombre, nativa->aridad, total);
        Valor resultado = nativa->funcion(vm, total, vm->sp - total);
        vm->sp = guardado;
        return resultado;
    }
    if (callee.etiqueta == T_OBJ && callee.v.obj->tipo == O_ANFITRION) {
        Anfitrion *anfitrion = (Anfitrion *)callee.v.obj;
        if (!anfitrion->activo) error_en(0, "la función anfitriona '%s' ya no está registrada", anfitrion->nombre);
        return llamar_anfitrion(anfitrion, argc, args);
    }
    if (callee.etiqueta == T_OBJ && callee.v.obj->tipo == O_NATIVA) {
        Nativa *nativa = (Nativa *)callee.v.obj;
        if (nativa->aridad >= 0 && nativa->aridad != (int8_t)argc)
            error_en(0, "%s() espera %d argumento(s), recibió %d",
                     nativa->nombre, nativa->aridad, argc);
        Valor *guardado = vm->sp;
        *vm->sp++ = callee;
        for (int i = 0; i < argc; i++) *vm->sp++ = args[i];
        Valor resultado = nativa->funcion(vm, argc, vm->sp - argc);
        vm->sp = guardado;
        return resultado;
    }
    if (callee.etiqueta != T_OBJ || callee.v.obj->tipo != O_FUNCION) {
        char texto[512];
        texto_de(callee, texto, sizeof(texto));
        error_en(0, "este valor no es una función: '%s'", texto);
    }
    Cierre *cierre = (Cierre *)callee.v.obj;
    Funcion *f = cierre->funcion;
    if (f->es_generador)
        error_en(0, "la función '%s' es un generador: usa 'generar %s(...)' para crearlo",
                 f->nombre->datos, f->nombre->datos);
    int con_defectos = f->codigo[0] == 57 /* DEFECTOS */;
    if ((uint32_t)argc > f->aridad || (!con_defectos && f->aridad != (uint32_t)argc))
        error_en(0, "la función '%s' espera %u argumento(s), recibió %d",
                 f->nombre->datos, f->aridad, argc);
    {   /* camino AOT (F8 paso 3) desde C */
        Valor sal;
        if (aot_intento(vm, f, argc, args, &sal)) return sal;
    }
    if (vm->marco - vm->marcos >= MARCOS_MAX - 1)
        error_en(0, "desbordamiento de pila (¿recursión infinita?)");
    Valor *guardado = vm->sp;
    *vm->sp++ = callee;
    for (int i = 0; i < argc; i++) *vm->sp++ = args[i];
    Valor *nueva_base = vm->sp - argc - 1;
    for (uint32_t i = (uint32_t)argc; i < f->n_slots; i++)
        *vm->sp++ = i < f->aridad ? de_centinela() : de_nulo();
    Marco *piso_anterior = vm->piso_marco;
    vm->piso_marco = vm->marco;
    vm->marco += 1;
    vm->marco->funcion = f;
    vm->marco->base = nueva_base + 1;
    vm->marco->ip = f->codigo;
    vm->marco->upvalues = cierre->upvalues;
    vm->marco->n_upvalues = cierre->n_upvalues;
    vm->marco->n_manejadores = vm->n_manejadores;
    vm->marco->n_args = (uint32_t)argc;

    uint32_t nivel = vm->n_niveles;
    if (nivel >= 256) error_en(0, "demasiadas llamadas anidadas desde nativas");
    /* el marco que llama es el suelo de este nivel: un 'intenta' de más arriba
     * no se puede reanudar aquí (su pila de C ya no existe) */
    vm->niveles[nivel].piso = vm->marco - 1;
    vm->n_niveles = nivel + 1;
    vm->pc_inicio = 0;
    for (;;) {
        if (setjmp(vm->niveles[nivel].salto) != 0) {
            vm->n_niveles = nivel;
            if (vm->n_manejadores == 0) {
                /* nada que atrapar aquí: fuera */
                if (vm->n_niveles > 0) longjmp(vm->niveles[vm->n_niveles - 1].salto, 1);
                jp_saltar_error(vm);
            }
            Maneja *m = &vm->manejadores[vm->n_manejadores - 1];
            if (m->marco <= vm->niveles[nivel].piso) {
                /* el 'intenta' es de más arriba: que lo atrape un nivel de fuera */
                if (vm->n_niveles > 0) longjmp(vm->niveles[vm->n_niveles - 1].salto, 1);
                jp_saltar_error(vm);
            }
            vm->n_manejadores -= 1;
            vm->marco = m->marco;
            vm->sp = m->sp;
            vm->pc_inicio = m->pc;
            vm->piso_marco = vm->niveles[nivel].piso;
            vm->n_niveles = nivel + 1;
            continue;
        }
        bucle(vm->pc_inicio);
        break;
    }
    vm->n_niveles = nivel;
    vm->piso_marco = piso_anterior;
    Valor resultado = vm->ultimo_valor;
    vm->sp = guardado;
    return resultado;
}

/* Reanuda un generador. Devuelve 1 si cedió un valor (queda en
 * g->ultimo_valor) y 0 si terminó. Mismo sobre que llamar_valor: guarda el
 * estado del llamador, instala el marco del generador encima y corre el
 * bucle hasta un OP_PRODUCIR (suspender) o un retorno al piso (terminar). */
static int gen_reanudar(Generador *g) {
    if (g->estado == 2) return 0;
    if (g->estado == 1)
        error_en(0, "el generador ya está corriendo: no puede reanudarse desde dentro");
    Valor *sp_externo = vm->sp;
    Marco *marco_externo = vm->marco;
    uint32_t nm_externo = vm->n_manejadores;
    uint32_t niveles_externo = vm->n_niveles;
    Marco *piso_externo = vm->piso_marco;
    uint32_t pc_externo = vm->pc_inicio;
    Generador *gen_externo = vm->gen_actual;
    Funcion *f = g->funcion;

    if (vm->marco - vm->marcos >= MARCOS_MAX - 1)
        error_en(0, "desbordamiento de pila (¿recursión infinita?)");
    Valor *nueva_base = sp_externo;
    uint32_t copiados;
    if (g->estado == 3) {
        /* primer arranque: los args son los primeros locales, el resto
         * de slots con centinela/nulo (el prólogo DEFECTOS los llena) */
        copiados = g->n_args;
        for (uint32_t i = copiados; i < f->n_slots; i++)
            g->pila[i] = i < f->aridad ? de_centinela() : de_nulo();
        copiados = f->n_slots;
    } else {
        copiados = g->n_pila;
    }
    memcpy(nueva_base, g->pila, sizeof(Valor) * copiados);
    vm->sp = nueva_base + copiados;
    vm->marco = marco_externo + 1;
    if (g->estado != 3) *vm->marco = g->marco_guardado;
    vm->marco->funcion = f;
    vm->marco->base = nueva_base;
    vm->marco->upvalues = g->cierre->upvalues;
    vm->marco->n_upvalues = g->cierre->n_upvalues;
    vm->marco->n_manejadores = nm_externo;
    vm->marco->n_args = g->n_args;
    vm->marco->ip = g->ip_guardado ? g->ip_guardado : f->codigo;
    vm->piso_marco = marco_externo;
    /* restaurar los 'intenta' que el generador dejó abiertos al suspender */
    if (g->estado != 3 && g->n_manejadores_guardados) {
        if (nm_externo + g->n_manejadores_guardados > 64)
            error_en(0, "demasiados manejadores");
        for (uint32_t i = 0; i < g->n_manejadores_guardados; i++) {
            Maneja *m = &vm->manejadores[nm_externo + i];
            m->marco = vm->marco + g->manejadores[i].diff_marco;
            m->sp = nueva_base + g->manejadores[i].offset_sp;
            m->pc = g->manejadores[i].pc;
        }
        vm->n_manejadores = nm_externo + g->n_manejadores_guardados;
    }
    vm->gen_actual = g;
    g->estado = 1;

    uint32_t nivel = vm->n_niveles;
    if (nivel >= 256) error_en(0, "demasiadas llamadas anidadas desde nativas");
    vm->niveles[nivel].piso = marco_externo;
    vm->n_niveles = nivel + 1;
    vm->pc_inicio = g->ip_guardado ? (uint32_t)(g->ip_guardado - f->codigo) : 0;
    (void)pc_externo;
    for (;;) {
        if (setjmp(vm->niveles[nivel].salto) != 0) {
            vm->n_niveles = nivel;
            if (vm->n_manejadores == 0 ||
                vm->manejadores[vm->n_manejadores - 1].marco <= vm->niveles[nivel].piso) {
                /* error sin 'intenta' dentro del generador: termina y
                 * se propaga al llamador */
                g->estado = 2;
                g->ip_guardado = NULL;
                vm->sp = sp_externo;
                vm->marco = marco_externo;
                vm->piso_marco = piso_externo;
                vm->n_manejadores = nm_externo;
                vm->n_niveles = niveles_externo;
                vm->gen_actual = gen_externo;
                if (vm->n_niveles > 0)
                    longjmp(vm->niveles[vm->n_niveles - 1].salto, 1);
                jp_saltar_error(vm);
            }
            Maneja *m = &vm->manejadores[vm->n_manejadores - 1];
            vm->n_manejadores -= 1;
            vm->marco = m->marco;
            vm->sp = m->sp;
            vm->pc_inicio = m->pc;
            vm->piso_marco = vm->niveles[nivel].piso;
            vm->n_niveles = nivel + 1;
            vm->error_activo = 0;   /* el 'intenta' lo atrapó */
            continue;
        }
        bucle(vm->pc_inicio);
        break;
    }
    vm->n_niveles = niveles_externo;
    vm->piso_marco = piso_externo;
    vm->n_manejadores = nm_externo;
    vm->marco = marco_externo;
    vm->sp = sp_externo;
    vm->gen_actual = gen_externo;
    if (g->tiene_valor) {
        g->tiene_valor = 0;
        return 1;
    }
    g->estado = 2;
    g->ip_guardado = NULL;
    return 0;
}

static Valor nativa_siguiente(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    Valor gv = args[0];
    if (gv.etiqueta != T_OBJ || gv.v.obj->tipo != O_GENERADOR)
        error_en(0, "siguiente() espera un generador (crea uno con 'generar f(...)')");
    Generador *gen = (Generador *)gv.v.obj;
    if (!gen_reanudar(gen)) return de_nulo();
    return gen->ultimo_valor;
}

/* raiz[0] = secuencia copiada · raiz[1] = resultado · raiz[2] = temporal */
#define RAICES_ORDEN()                                              \
    Valor *raiz = vm->sp;                                           \
    raiz[0] = de_nulo(); raiz[1] = de_nulo(); raiz[2] = de_nulo();  \
    vm->sp += 3

static Valor nativa_mapear(VM *v, int argc, Valor *args) {
    (void)v;
    RAICES_ORDEN();
    raiz[0] = de_lista(secuencia_para(args[0], "mapear"));
    Lista *original = (Lista *)raiz[0].v.obj;
    raiz[1] = de_lista(nueva_lista(original->largo));
    for (uint32_t i = 0; i < original->largo; i++) {
        raiz[2] = original->elementos[i];
        raiz[2] = llamar_valor(args[1], 1, &raiz[2]);
        lista_agregar((Lista *)raiz[1].v.obj, raiz[2]);
    }
    Valor salida = raiz[1];
    vm->sp = raiz;
    return salida;
}

static Valor nativa_filtrar(VM *v, int argc, Valor *args) {
    (void)v;
    RAICES_ORDEN();
    raiz[0] = de_lista(secuencia_para(args[0], "filtrar"));
    Lista *original = (Lista *)raiz[0].v.obj;
    raiz[1] = de_lista(nueva_lista(4));
    for (uint32_t i = 0; i < original->largo; i++) {
        raiz[2] = original->elementos[i];
        Valor prueba = llamar_valor(args[1], 1, &raiz[2]);
        if (es_verdad(prueba)) lista_agregar((Lista *)raiz[1].v.obj, raiz[2]);
    }
    Valor salida = raiz[1];
    vm->sp = raiz;
    return salida;
}

static Valor nativa_para_cada(VM *v, int argc, Valor *args) {
    (void)v;
    RAICES_ORDEN();
    raiz[0] = de_lista(secuencia_para(args[0], "para_cada"));
    Lista *original = (Lista *)raiz[0].v.obj;
    for (uint32_t i = 0; i < original->largo; i++) {
        raiz[2] = original->elementos[i];
        llamar_valor(args[1], 1, &raiz[2]);
    }
    vm->sp = raiz;
    return de_nulo();
}

static Valor nativa_reducir(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc != 2 && argc != 3) error_en(0, "reducir() espera 2 o 3 argumentos");
    RAICES_ORDEN();
    raiz[0] = de_lista(secuencia_para(args[0], "reducir"));
    Lista *original = (Lista *)raiz[0].v.obj;
    uint32_t inicio = 1;
    if (argc == 3) { raiz[1] = args[2]; inicio = 0; }
    else if (original->largo > 0) raiz[1] = original->elementos[0];
    else {
        vm->sp = raiz;
        error_en(0, "reducir() de una lista vacía necesita un valor inicial");
    }
    for (uint32_t i = inicio; i < original->largo; i++) {
        Valor argumentos[2];
        argumentos[0] = raiz[1];
        argumentos[1] = original->elementos[i];
        raiz[1] = llamar_valor(args[1], 2, argumentos);
    }
    Valor salida = raiz[1];
    vm->sp = raiz;
    return salida;
}

/* ordenar() estable: inserción (como el binary insertion sort de CPython en
 * listas cortas). Se comparan claves y se mueven elementos y claves a la vez. */
static void ordenar_estable(Lista *elementos, Lista *claves) {
    for (uint32_t i = 1; i < elementos->largo; i++) {
        Valor clave = claves->elementos[i], elemento = elementos->elementos[i];
        uint32_t j = i;
        while (j > 0 && valor_menor(clave, claves->elementos[j - 1])) {
            claves->elementos[j] = claves->elementos[j - 1];
            elementos->elementos[j] = elementos->elementos[j - 1];
            j -= 1;
        }
        barrera_escritura((Obj *)claves);
        barrera_escritura((Obj *)elementos);
        claves->elementos[j] = clave;
        elementos->elementos[j] = elemento;
    }
}

static Valor nativa_ordenar(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc != 1 && argc != 2) error_en(0, "ordenar() espera 1 o 2 argumentos");
    RAICES_ORDEN();
    raiz[0] = de_lista(secuencia_para(args[0], "ordenar"));
    Lista *original = (Lista *)raiz[0].v.obj;
    raiz[1] = de_lista(nueva_lista(original->largo));
    for (uint32_t i = 0; i < original->largo; i++)
        lista_agregar((Lista *)raiz[1].v.obj, original->elementos[i]);
    Lista *claves = nueva_lista(original->largo);
    raiz[2] = de_lista(claves);
    if (argc == 2) {
        for (uint32_t i = 0; i < original->largo; i++) {
            Valor argumento = original->elementos[i];
            lista_agregar(claves, llamar_valor(args[1], 1, &argumento));
        }
    } else {
        for (uint32_t i = 0; i < original->largo; i++) lista_agregar(claves, original->elementos[i]);
    }
    ordenar_estable((Lista *)raiz[1].v.obj, claves);
    Valor salida = raiz[1];
    vm->sp = raiz;
    return salida;
}


/* -------------------------------------------------------- despachador */

/* frontera VM→nativo (deopt por llamada): si la función tiene código AOT y
 * los argumentos son del modo (enteros en modo entero; números en modo
 * flotante), corre nativo; un desborde o un valor inesperado vuelve como
 * centinela y se re-ejecuta en el intérprete */
static int aot_intento(VM *v, Funcion *f, int argc, Valor *args, Valor *salida) {
    if (!f->nativo || argc != (int)f->aridad) return 0;
    if (f->nativo_flotante) {
        for (int i = 0; i < argc; i++)
            if (!es_numero(args[i])) return 0; /* bool/texto/nulo -> intérprete */
        double r = ((AotFnD)f->nativo)(
            argc > 0 ? a_double(args[0]) : 0,
            argc > 1 ? a_double(args[1]) : 0,
            argc > 2 ? a_double(args[2]) : 0);
        uint64_t bits;
        memcpy(&bits, &r, 8);
        if (bits == AOT_SENT_F) return 0; /* deopt: re-ejecutar en el intérprete */
        /* paridad con JP: 5.0 se devuelve como entero 5 */
        double lim = 9223372036854775808.0;
        if (r == floor(r) && r >= -lim && r < lim) *salida = de_entero((int64_t)r);
        else *salida = de_decimal(r);
        (void)v;
        return 1;
    }
    for (int i = 0; i < argc; i++)
        if (args[i].etiqueta != T_INT) return 0;
    int64_t r = ((AotFn)f->nativo)(
        argc > 0 ? args[0].v.entero : 0,
        argc > 1 ? args[1].v.entero : 0,
        argc > 2 ? args[2].v.entero : 0);
    if (r == AOT_SENTINEL) return 0;
    (void)v;
    *salida = de_entero(r);
    return 1;
}

static void bucle_interno(uint32_t pc_inicio) {   /* el bucle real; el envoltorio está abajo */
    static const void *etiquetas[] = {
        &&L_NOP, &&L_CONST_I, &&L_CONST_D, &&L_CONST_S, &&L_NULO, &&L_VERDADERO,
        &&L_FALSO, &&L_GET_LOCAL, &&L_SET_LOCAL, &&L_GET_CELDA, &&L_SET_CELDA,
        &&L_GET_GLOBAL, &&L_SET_GLOBAL, &&L_DECL_GLOBAL, &&L_GET_UPVAL, &&L_SET_UPVAL,
        &&L_POP, &&L_DUP, &&L_SUMA, &&L_RESTA, &&L_MULT, &&L_DIV, &&L_MOD, &&L_POT,
        &&L_NEG, &&L_NO, &&L_IGUAL, &&L_DIF, &&L_MENOR, &&L_MAYOR, &&L_MENOR_IG,
        &&L_MAYOR_IG, &&L_SALTO, &&L_SALTO_FALSO, &&L_SALTO_FALSO_MANTENER,
        &&L_SALTO_VERDAD_MANTENER, &&L_IMPRIMIR, &&L_LLAMAR, &&L_RETORNAR,
        &&L_RETORNAR_NULO, &&L_LISTA, &&L_RANGO, &&L_INDICE, &&L_INDICE_ASIG,
        &&L_CIERRE, &&L_CELDA, &&L_ITER_INIT, &&L_ITER_NEXT, &&L_ITER_NEXT_CELDA,
        &&L_EXPR_SENT, &&L_FIN, &&L_DICT, &&L_MANEJAR, &&L_FIN_MANEJAR, &&L_ERROR_EN,
        &&L_SALTO_NO_NULO_MANTENER, &&L_CREAR_CLASE, &&L_DEFECTOS,
        &&L_SALTAR_SI_HAY_VALOR, &&L_ITER_NEXT_PAR, &&L_ITER_NEXT_PAR_CELDA,
        &&L_DESESTRUCTURAR, &&L_VERIFICAR_TIPO, &&L_VERIFICAR_ARG, &&L_VERIFICAR_RET,
        &&L_IMPORTAR, &&L_LANZAR, &&L_RELANZAR,
        &&L_PRODUCIR, &&L_GEN_CREAR,
        /* superinstrucciones (F8) */
        &&L_LOCAL_MENOS_CONST, &&L_IGUAL_SF, &&L_DIF_SF, &&L_MENOR_SF,
        &&L_MAYOR_SF, &&L_MENOR_IG_SF, &&L_MAYOR_IG_SF,
        &&L_GET_LOCAL_E, &&L_SET_LOCAL_E, &&L_LLAMAR_DIRECTO,
        &&L_LC_IGUAL_F, &&L_LC_DIF_F, &&L_LC_MENOR_F, &&L_LC_MAYOR_F,
        &&L_LC_MENOR_IG_F, &&L_LC_MAYOR_IG_F,
        /* el despacho enmascara con 0xFF: el resto son opcodes inválidos */
        [86 ... 255] = &&L_OP_INVALIDO,
    };

    #define PUSH(v) (*vm->sp++ = (v))
    #define POP() (*(--vm->sp))
    #define LEER_U32() (*ip++)
    #define LEER_I32() ((int32_t)*ip++)
    #define LEER_I64() (ip += 2, \
        (int64_t)(((uint64_t)ip[-2]) | ((uint64_t)ip[-1] << 32)))
    #define LEER_F64() (ip += 2, \
        (double)((union { uint64_t bits; double d; }){.bits = \
            (uint64_t)ip[-2] | ((uint64_t)ip[-1] << 32)}).d)

    Marco *marco = vm->marco;
    register uint32_t *ip = marco->funcion->codigo + pc_inicio;
    register Valor *base = marco->base;
    uint64_t pasos = 0;
    /* compartidos entre L_LLAMAR, L_LLAMAR_DIRECTO y cuerpo_llamada */
    uint32_t argc_ll;
    Valor callee_ll;

    #define SIGUIENTE() do { \
        if (++pasos >= PASOS_LOTE) { pasos = 0; run_ceder(); } \
        goto *etiquetas[(uint32_t)*ip++ & 0xFF]; \
    } while (0)
    #define ACTUALIZAR_IP() (vm->marco->ip = ip)
    #define RECARGAR() (marco = vm->marco, ip = marco->ip, base = marco->base)

    SIGUIENTE();

L_NOP:
    SIGUIENTE();
L_CONST_I: {
    int64_t valor = LEER_I64();
    PUSH(de_entero(valor));
    SIGUIENTE();
}
L_CONST_D: {
    double valor = LEER_F64();
    PUSH(de_decimal(valor));
    SIGUIENTE();
}
L_CONST_S: {
    uint32_t indice = LEER_U32();
    PUSH(de_texto(marco->funcion->const_s[indice]));
    SIGUIENTE();
}
L_NULO: PUSH(de_nulo()); SIGUIENTE();
L_VERDADERO: PUSH(de_bool(1)); SIGUIENTE();
L_FALSO: PUSH(de_bool(0)); SIGUIENTE();

L_GET_LOCAL: {
    uint32_t slot = LEER_U32();
    PUSH(base[slot]);
    SIGUIENTE();
}
L_SET_LOCAL: {
    uint32_t slot = LEER_U32();
    base[slot] = vm->sp[-1];
    SIGUIENTE();
}
L_GET_CELDA: {
    uint32_t slot = LEER_U32();
    PUSH(((Celda *)base[slot].v.obj)->valor);
    SIGUIENTE();
}
L_SET_CELDA: {
    uint32_t slot = LEER_U32();
    barrera_escritura(base[slot].v.obj);
    ((Celda *)base[slot].v.obj)->valor = vm->sp[-1];
    SIGUIENTE();
}
L_GET_GLOBAL: {
    uint32_t indice = marco->funcion->gbase + LEER_U32();
    Global *g = &vm->globales[indice];
    if (!g->definido) {
        ACTUALIZAR_IP();
        error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                 "variable no definida: '%s'", g->nombre->datos);
    }
    PUSH(g->valor);
    SIGUIENTE();
}
L_SET_GLOBAL: {
    uint32_t indice = marco->funcion->gbase + LEER_U32();
    Global *g = &vm->globales[indice];
    if (!g->definido) {
        ACTUALIZAR_IP();
        error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                 "variable no definida: '%s' (usa 'var' para declararla)", g->nombre->datos);
    }
    g->valor = vm->sp[-1];
    SIGUIENTE();
}
L_DECL_GLOBAL: {
    uint32_t indice = marco->funcion->gbase + LEER_U32();
    Global *g = &vm->globales[indice];
    g->valor = vm->sp[-1];
    g->definido = 1;
    SIGUIENTE();
}
L_GET_UPVAL: {
    uint32_t indice = LEER_U32();
    PUSH(((Celda *)marco->upvalues[indice])->valor);
    SIGUIENTE();
}
L_SET_UPVAL: {
    uint32_t indice = LEER_U32();
    barrera_escritura(marco->upvalues[indice]);
    ((Celda *)marco->upvalues[indice])->valor = vm->sp[-1];
    SIGUIENTE();
}
L_POP: vm->sp--; SIGUIENTE();
L_DUP: {
    Valor v = vm->sp[-1];
    PUSH(v);
    SIGUIENTE();
}

L_SUMA: {
    Valor b = POP(), a = POP();
    if (a.etiqueta == T_INT && b.etiqueta == T_INT) {
        int64_t r;
        if (!__builtin_add_overflow(a.v.entero, b.v.entero, &r)) { PUSH(de_entero(r)); SIGUIENTE(); }
    }
    if (a.etiqueta == T_DBL && b.etiqueta == T_DBL) {
        PUSH(de_decimal(a.v.decimal + b.v.decimal));
        SIGUIENTE();
    }
    PUSH(op_suma(a, b, (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1)));
    SIGUIENTE();
}
L_RESTA: {
    Valor b = POP(), a = POP();
    if (a.etiqueta == T_INT && b.etiqueta == T_INT) {
        int64_t r;
        if (!__builtin_sub_overflow(a.v.entero, b.v.entero, &r)) { PUSH(de_entero(r)); SIGUIENTE(); }
    }
    PUSH(op_resta(a, b, (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1)));
    SIGUIENTE();
}
L_MULT: {
    Valor b = POP(), a = POP();
    if (a.etiqueta == T_INT && b.etiqueta == T_INT) {
        int64_t r;
        if (!__builtin_mul_overflow(a.v.entero, b.v.entero, &r)) { PUSH(de_entero(r)); SIGUIENTE(); }
    }
    PUSH(op_mult(a, b, (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1)));
    SIGUIENTE();
}
L_DIV: {
    Valor b = POP(), a = POP();
    if (a.etiqueta == T_INT && b.etiqueta == T_INT && b.v.entero != 0 && a.v.entero % b.v.entero == 0) {
        PUSH(de_entero(a.v.entero / b.v.entero));
        SIGUIENTE();
    }
    PUSH(op_div(a, b, (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1)));
    SIGUIENTE();
}
L_MOD: {
    Valor b = POP(), a = POP();
    PUSH(op_mod(a, b, (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1)));
    SIGUIENTE();
}
L_POT: {
    Valor b = POP(), a = POP();
    PUSH(op_potencia(a, b, (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1)));
    SIGUIENTE();
}
L_NEG: {
    Valor a = POP();
    if (a.etiqueta == T_INT) PUSH(de_entero(-a.v.entero));
    else if (a.etiqueta == T_DBL) PUSH(de_decimal(-a.v.decimal));
    else {
        char texto[256];
        texto_de(a, texto, sizeof(texto));
        ACTUALIZAR_IP();
        error_en(0, "el operador '-' espera números, recibió '%s'", texto);
    }
    SIGUIENTE();
}
L_NO: {
    Valor a = POP();
    PUSH(de_bool(!es_verdad(a)));
    SIGUIENTE();
}

L_IGUAL: {
    Valor b = POP(), a = POP();
    PUSH(de_bool(iguales(a, b)));
    SIGUIENTE();
}
L_DIF: {
    Valor b = POP(), a = POP();
    PUSH(de_bool(!iguales(a, b)));
    SIGUIENTE();
}
#define SALTO_COMPARACION(simbolo, expresion)                                          \
    {                                                                                  \
        Valor b = POP(), a = POP();                                                    \
        if (a.etiqueta == T_INT && b.etiqueta == T_INT) {                              \
            PUSH(de_bool(a.v.entero simbolo b.v.entero));                              \
            SIGUIENTE();                                                               \
        }                                                                              \
        exigir_numeros(a, b, expresion,                                                \
                       (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1));    \
        PUSH(de_bool(a_double(a) simbolo a_double(b)));                                \
        SIGUIENTE();                                                                   \
    }
L_MENOR: SALTO_COMPARACION(<, "<")
L_MAYOR: SALTO_COMPARACION(>, ">")
L_MENOR_IG: SALTO_COMPARACION(<=, "<=")
L_MAYOR_IG: SALTO_COMPARACION(>=, ">=")
#undef SALTO_COMPARACION

/* ---- superinstrucciones (F8) ---- */

L_GET_LOCAL_E: {
    uint32_t slot = (uint32_t)ip[-1] >> 8;
    PUSH(base[slot]);
    SIGUIENTE();
}
L_SET_LOCAL_E: {
    uint32_t slot = (uint32_t)ip[-1] >> 8;
    base[slot] = vm->sp[-1];
    SIGUIENTE();
}
L_LOCAL_MENOS_CONST: {
    uint32_t slot = LEER_U32();
    int64_t cst = LEER_I32();
    Valor a = base[slot];
    if (a.etiqueta == T_INT) {
        int64_t r;
        if (!__builtin_sub_overflow(a.v.entero, cst, &r)) { PUSH(de_entero(r)); SIGUIENTE(); }
    }
    PUSH(op_resta(a, de_entero(cst), (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 3)));
    SIGUIENTE();
}
#define SALTO_COMPARACION_SF(simbolo, expresion)                                       \
    {                                                                                  \
        int32_t relativo = LEER_I32();                                                 \
        Valor b = POP(), a = POP();                                                    \
        int verdad;                                                                    \
        if (a.etiqueta == T_INT && b.etiqueta == T_INT) {                              \
            verdad = (a.v.entero simbolo b.v.entero);                                  \
        } else {                                                                       \
            exigir_numeros(a, b, expresion,                                            \
                           (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 2)); \
            verdad = (a_double(a) simbolo a_double(b));                                \
        }                                                                              \
        if (!verdad) ip = ip + relativo;                                               \
        SIGUIENTE();                                                                   \
    }
L_IGUAL_SF: {
    int32_t relativo = LEER_I32();
    Valor b = POP(), a = POP();
    if (!iguales(a, b)) ip = ip + relativo;
    SIGUIENTE();
}
L_DIF_SF: {
    int32_t relativo = LEER_I32();
    Valor b = POP(), a = POP();
    if (iguales(a, b)) ip = ip + relativo;
    SIGUIENTE();
}
L_MENOR_SF: SALTO_COMPARACION_SF(<, "<")
L_MAYOR_SF: SALTO_COMPARACION_SF(>, ">")
L_MENOR_IG_SF: SALTO_COMPARACION_SF(<=, "<=")
L_MAYOR_IG_SF: SALTO_COMPARACION_SF(>=, ">=")
#undef SALTO_COMPARACION_SF

/* local cmp const, salta: base[slot] frente a una constante, salto si falso */
#define LC_CONST_F(simbolo, expresion)                                                 \
    {                                                                                  \
        uint32_t slot = LEER_U32();                                                    \
        int64_t cst = LEER_I32();                                                      \
        int32_t relativo = LEER_I32();                                                 \
        Valor a = base[slot];                                                          \
        int verdad;                                                                    \
        if (a.etiqueta == T_INT) {                                                     \
            verdad = (a.v.entero simbolo cst);                                         \
        } else {                                                                       \
            Valor cb = de_entero(cst);                                                 \
            if (expresion[0] == 'i') verdad = iguales(a, cb);                          \
            else if (expresion[0] == 'd') verdad = !iguales(a, cb);                    \
            else {                                                                     \
                exigir_numeros(a, cb, expresion,                                       \
                               (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 4)); \
                verdad = (a_double(a) simbolo a_double(cb));                           \
            }                                                                          \
        }                                                                              \
        if (!verdad) ip = ip + relativo;                                               \
        SIGUIENTE();                                                                   \
    }
L_LC_IGUAL_F: LC_CONST_F(==, "igual")
L_LC_DIF_F: LC_CONST_F(!=, "diferente")
L_LC_MENOR_F: LC_CONST_F(<, "<")
L_LC_MAYOR_F: LC_CONST_F(>, ">")
L_LC_MENOR_IG_F: LC_CONST_F(<=, "<=")
L_LC_MAYOR_IG_F: LC_CONST_F(>=, ">=")
#undef LC_CONST_F
L_OP_INVALIDO:
    ACTUALIZAR_IP();
    error_en(0, "opcode inválido: %u", (unsigned)ip[-1]);
    SIGUIENTE();

L_SALTO: {
    int32_t relativo = LEER_I32();
    ip = ip + relativo; /* el relativo cuenta palabras desde la instrucción siguiente */
    SIGUIENTE();
}
L_SALTO_FALSO: {
    int32_t relativo = LEER_I32();
    Valor condicion = POP();
    if (!es_verdad(condicion)) ip = ip + relativo;
    SIGUIENTE();
}
L_SALTO_FALSO_MANTENER: {
    int32_t relativo = LEER_I32();
    if (!es_verdad(vm->sp[-1])) ip = ip + relativo;
    SIGUIENTE();
}
L_SALTO_VERDAD_MANTENER: {
    int32_t relativo = LEER_I32();
    if (es_verdad(vm->sp[-1])) ip = ip + relativo;
    SIGUIENTE();
}
L_SALTO_NO_NULO_MANTENER: {
    int32_t relativo = LEER_I32();
    if (vm->sp[-1].etiqueta != T_NULO) ip = ip + relativo;
    SIGUIENTE();
}
L_IMPRIMIR: {
    uint32_t argc = LEER_U32();
    Valor *args = vm->sp - argc;
    for (uint32_t i = 0; i < argc; i++) {
        char texto[4096];
        texto_de(args[i], texto, sizeof(texto));
        if (i) putchar(' ');
        fputs(texto, stdout);
    }
    putchar('\n');
    vm->sp -= argc;
    SIGUIENTE();
}

L_LLAMAR: {
    argc_ll = LEER_U32();
    callee_ll = vm->sp[-1 - (int32_t)argc_ll];
    goto cuerpo_llamada;
}
L_LLAMAR_DIRECTO: {
    uint32_t rel = LEER_U32();
    uint32_t argc = LEER_U32();
    uint32_t gidx = marco->funcion->gbase + rel;
    Global *g = &vm->globales[gidx];
    Valor callee = g->valor;
    if (callee.etiqueta == T_OBJ && callee.v.obj == llamada_directo_obj[gidx]) {
        /* camino rápido: la global sigue apuntando al mismo cierre */
        Cierre *cierre = (Cierre *)callee.v.obj;
        Funcion *f = cierre->funcion;
        int con_defectos = f->codigo[0] == 57;
        if (argc > f->aridad || (!con_defectos && argc != f->aridad)) {
            ACTUALIZAR_IP();
            error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                     "la función '%s' espera %u argumento(s), recibió %u",
                     f->nombre->datos, f->aridad, argc);
        }
        {   /* camino AOT (F8 paso 3): sin marco nuevo */
            Valor sal;
            if (aot_intento(vm, f, (int)argc, vm->sp - argc, &sal)) {
                ACTUALIZAR_IP();
                vm->sp -= argc;
                PUSH(sal);
                SIGUIENTE();
            }
        }
        if (vm->marco - vm->marcos >= MARCOS_MAX - 1)
            error_en(0, "desbordamiento de pila (¿recursión infinita?)");
        /* mismo layout que LLAMAR: el callee queda bajo los args */
        memmove(vm->sp - argc + 1, vm->sp - argc, sizeof(Valor) * argc);
        vm->sp[-(int32_t)argc] = callee;
        vm->sp += 1;
        Valor *nueva_base = vm->sp - argc - 1;
        for (uint32_t i = argc; i < f->n_slots; i++)
            *vm->sp++ = i < f->aridad ? de_centinela() : de_nulo();
        ACTUALIZAR_IP();
        vm->marco += 1;
        vm->marco->funcion = f;
        vm->marco->base = nueva_base + 1;
        vm->marco->ip = f->codigo;
        vm->marco->upvalues = cierre->upvalues;
        vm->marco->n_upvalues = cierre->n_upvalues;
        vm->marco->n_manejadores = vm->n_manejadores;
        vm->marco->n_args = argc;
        RECARGAR();
        SIGUIENTE();
    }
    if (!g->definido) {
        ACTUALIZAR_IP();
        error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                 "variable no definida: '%s'", g->nombre->datos);
    }
    /* llenar o vaciar la caché según lo que traiga la global */
    if (callee.etiqueta == T_OBJ && callee.v.obj->tipo == O_FUNCION &&
        !((Cierre *)callee.v.obj)->funcion->es_generador) {
        llamada_directo_obj[gidx] = callee.v.obj;
        llamada_directo_fun[gidx] = ((Cierre *)callee.v.obj)->funcion;
    } else {
        llamada_directo_obj[gidx] = NULL;
        llamada_directo_fun[gidx] = NULL;
    }
    /* insertar el callee bajo los args y seguir como en LLAMAR */
    memmove(vm->sp - argc + 1, vm->sp - argc, sizeof(Valor) * argc);
    vm->sp[-(int32_t)argc] = callee;
    vm->sp += 1;
    callee_ll = callee;
    argc_ll = argc;
    goto cuerpo_llamada;
}
cuerpo_llamada: {
    uint32_t argc = argc_ll;
    Valor callee = callee_ll;
    if (callee.etiqueta == T_OBJ && callee.v.obj->tipo == O_LIGADA) {
        /* "hola".mayusculas() -> mayusculas("hola"): el receptor entra como
         * primer argumento y el callee pasa a ser la nativa. */
        Ligada *lig = (Ligada *)callee.v.obj;
        Nativa *nativa = nativa_por_nombre(lig->nombre);
        if (!nativa) {
            ACTUALIZAR_IP();
            error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                     "no existe el método '%.*s'",
                     (int)lig->nombre->largo, lig->nombre->datos);
        }
        /* se corre un hueco hacia arriba para meter el receptor como args[0] */
        memmove(vm->sp - argc + 1, vm->sp - argc, sizeof(Valor) * argc);
        vm->sp[-(int32_t)argc] = lig->receptor;
        vm->sp += 1;
        vm->sp[-2 - (int32_t)argc] = de_objeto((Obj *)nativa);
        argc += 1;
        callee = de_objeto((Obj *)nativa);
    }
    if (callee.etiqueta != T_OBJ)
        error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                 "esto no es una función");
    Obj *obj = callee.v.obj;
    if (obj->tipo == O_NATIVA) {
        Nativa *n = (Nativa *)obj;
        if (n->aridad >= 0 && n->aridad != (int8_t)argc) {
            ACTUALIZAR_IP();
            error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                     "%s() espera %d argumento(s), recibió %u", n->nombre, n->aridad, argc);
        }
        Valor resultado = n->funcion(vm, (int)argc, vm->sp - argc);
        vm->sp -= argc + 1;
        PUSH(resultado);
        SIGUIENTE();
    }
    if (obj->tipo == O_CLASE) {
        /* instanciar: objeto nuevo + su 'iniciar' si lo hay */
        Clase *cl = (Clase *)obj;
        int linea = (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1);
        Cierre *ini = buscar_metodo_cstr(cl, "iniciar");
        Instancia *ins = nuevo_objeto(sizeof(Instancia), O_INSTANCIA);
        ins->clase = cl;
        ins->campos = nuevo_dicto();
        Valor valor_ins = de_objeto((Obj *)ins);
        if (!ini) {
            if (argc > 0)
                error_en(linea, "la clase '%.*s' no tiene un método 'iniciar' y no acepta argumentos",
                         (int)cl->nombre->largo, cl->nombre->datos);
            vm->sp -= argc + 1;
            PUSH(valor_ins);
            SIGUIENTE();
        }
        if (argc > ini->funcion->aridad - 1 ||
            (ini->funcion->codigo[0] != 57 /* DEFECTOS */ && argc != ini->funcion->aridad - 1))
            error_en(linea, "la clase '%.*s' espera %u argumento(s) en su 'iniciar', recibió %u",
                     (int)cl->nombre->largo, cl->nombre->datos,
                     ini->funcion->aridad - 1, argc);
        Valor *args_ini = memoria(sizeof(Valor) * (argc + 1));
        args_ini[0] = valor_ins;
        for (uint32_t i = 0; i < argc; i++)
            args_ini[i + 1] = vm->sp[(int32_t)i - (int32_t)argc];
        ACTUALIZAR_IP();
        llamar_valor(de_objeto((Obj *)ini), (int)argc + 1, args_ini);
        vm->bytes_reservados -= sizeof(Valor) * (argc + 1);
        free(args_ini);
        vm->sp -= argc + 1;
        PUSH(valor_ins);
        SIGUIENTE();
    }
    if (obj->tipo == O_ANFITRION) {
        Anfitrion *anf = (Anfitrion *)obj;
        Valor resultado = llamar_anfitrion(anf, (int)argc, vm->sp - argc);
        vm->sp -= argc + 1;
        PUSH(resultado);
        SIGUIENTE();
    }
    if (obj->tipo == O_METODO) {
        /* el receptor entra como primer argumento ('este') y el callee
         * pasa a ser el cierre del método: seguir por el camino normal */
        Metodo *mt = (Metodo *)obj;
        memmove(vm->sp - argc + 1, vm->sp - argc, sizeof(Valor) * argc);
        vm->sp += 1;
        vm->sp[-2 - (int32_t)argc] = de_objeto((Obj *)mt->cierre);
        vm->sp[-1 - (int32_t)argc] = mt->receptor;
        argc += 1;
        obj = (Obj *)mt->cierre;
    }
    if (obj->tipo != O_FUNCION) {
        char texto[256];
        texto_de(callee, texto, sizeof(texto));
        error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                 "este valor no es una función: '%s'", texto);
    }
    Cierre *cierre = (Cierre *)obj;
    Funcion *f = cierre->funcion;
    if (f->es_generador) {
        ACTUALIZAR_IP();
        error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                 "la función '%s' es un generador: usa 'generar %s(...)' para crearlo",
                 f->nombre->datos, f->nombre->datos);
    }
    {   /* camino AOT (F8 paso 3) */
        Valor sal;
        if (aot_intento(vm, f, (int)argc, vm->sp - argc, &sal)) {
            ACTUALIZAR_IP();
            vm->sp -= argc + 1;
            PUSH(sal);
            SIGUIENTE();
        }
    }
    int con_defectos = f->codigo[0] == 57 /* DEFECTOS */;
    if (argc > f->aridad || (!con_defectos && argc != f->aridad)) {
        ACTUALIZAR_IP();
        error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                 "la función '%s' espera %u argumento(s), recibió %u",
                 f->nombre->datos, f->aridad, argc);
    }
    if (vm->marco - vm->marcos >= MARCOS_MAX - 1)
        error_en(0, "desbordamiento de pila (¿recursión infinita?)");
    /* reutilizar los argumentos como primeros locales; los parámetros
     * que faltan llevan el centinela (su defecto los sustituye) */
    Valor *nueva_base = vm->sp - argc - 1;
    for (uint32_t i = argc; i < f->n_slots; i++)
        *vm->sp++ = i < f->aridad ? de_centinela() : de_nulo();
    ACTUALIZAR_IP();
    vm->marco += 1;
    vm->marco->funcion = f;
    vm->marco->base = nueva_base + 1;
    vm->marco->ip = f->codigo;
    vm->marco->upvalues = cierre->upvalues;
    vm->marco->n_upvalues = cierre->n_upvalues;
    vm->marco->n_manejadores = vm->n_manejadores;
    vm->marco->n_args = argc;
    RECARGAR();
    SIGUIENTE();
}

L_RETORNAR: {
    Valor resultado = POP();
    vm->marco->ip = ip;
    vm->n_manejadores = vm->marco->n_manejadores;  /* se van sus 'intenta' */
    vm->sp = base;          /* descarta locales y temporales del marco */
    vm->marco -= 1;
    if (vm->marco == vm->piso_marco) {
        vm->ultimo_valor = resultado;  /* se cierra el nivel: vuelve al que llamó */
        return;
    }
    vm->sp -= 1;            /* el callee estaba justo debajo de los locales */
    marco = vm->marco;
    ip = marco->ip;
    base = marco->base;
    PUSH(resultado);
    SIGUIENTE();
}
L_RETORNAR_NULO: {
    vm->marco->ip = ip;
    vm->n_manejadores = vm->marco->n_manejadores;
    vm->sp = base;
    vm->marco -= 1;
    if (vm->marco == vm->piso_marco) {
        /* No sobrescribir el valor de la última expresión evaluada:
           el retorno implícito de la función principal no debe borrar el
           resultado que la API pública expone como valor del programa. */
        return;
    }
    vm->sp -= 1;
    marco = vm->marco;
    ip = marco->ip;
    base = marco->base;
    PUSH(de_nulo());
    SIGUIENTE();
}

L_LISTA: {
    uint32_t n = LEER_U32();
    Lista *l = nueva_lista(n ? n : 1);
    Valor *inicio = vm->sp - n;
    for (uint32_t i = 0; i < n; i++) lista_agregar(l, inicio[i]);
    vm->sp -= n;
    PUSH(de_lista(l));
    quizas_recolectar();
    SIGUIENTE();
}
L_RANGO: {
    uint8_t tiene_paso = (uint8_t)*ip++;
    Valor paso = tiene_paso ? POP() : de_entero(1);
    Valor fin_v = POP(), inicio_v = POP();
    if (inicio_v.etiqueta == T_BOOL || !es_numero(inicio_v) || fin_v.etiqueta == T_BOOL || !es_numero(fin_v)) {
        char texto[256];
        texto_de(inicio_v.etiqueta == T_BOOL || !es_numero(inicio_v) ? inicio_v : fin_v, texto, sizeof(texto));
        ACTUALIZAR_IP();
        error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                 "el rango '..' espera números, recibió '%s'", texto);
    }
    int64_t i0 = a_entero(inicio_v), f0 = a_entero(fin_v);
    int64_t p;
    if (tiene_paso) {
        if (paso.etiqueta == T_BOOL || !es_numero(paso)) {
            char texto[256];
            texto_de(paso, texto, sizeof(texto));
            ACTUALIZAR_IP();
            error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                     "el paso de '..' espera un número, recibió '%s'", texto);
        }
        p = a_entero(paso);
        if (p <= 0) error_en(0, "el paso de '..' debe ser mayor que 0 (la dirección la deciden los extremos)");
        if (i0 > f0) p = -p;
    } else {
        p = i0 <= f0 ? 1 : -1;
    }
    Lista *l = nueva_lista(16);
    if (p > 0) for (int64_t i = i0; i <= f0; i += p) { lista_agregar(l, de_entero(i)); }
    else for (int64_t i = i0; i >= f0; i += p) { lista_agregar(l, de_entero(i)); }
    PUSH(de_lista(l));
    quizas_recolectar();
    SIGUIENTE();
}

L_INDICE: {
    Valor indice = POP(), objeto = POP();
    int linea = (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1);
    if (objeto.etiqueta == T_OBJ && objeto.v.obj->tipo == O_DICTO) {
        if (indice.etiqueta != T_OBJ || indice.v.obj->tipo != O_TEXTO)
            error_en(linea, "la clave de un diccionario debe ser texto");
        Dicto *d = (Dicto *)objeto.v.obj;
        Texto *clave = (Texto *)indice.v.obj;
        Valor *guardado = dicto_buscar(d, clave);
        if (guardado) {
            PUSH(*guardado);
            SIGUIENTE();
        }
        Nativa *metodo = metodo_de_valor(objeto, clave);  /* la clave manda; el método es el respaldo */
        if (metodo) {
            PUSH(de_ligada(metodo, objeto));
            SIGUIENTE();
        }
        char disponibles[512];
        size_t usado = 0;
        for (uint32_t i = 0; i < d->largo && usado < sizeof(disponibles) - 1; i++)
            usado += (size_t)snprintf(disponibles + usado, sizeof(disponibles) - usado, "%s%.*s",
                                      i ? ", " : "", (int)d->entradas[i].clave->largo,
                                      d->entradas[i].clave->datos);
        if (!usado) snprintf(disponibles, sizeof(disponibles), "ninguna");
        error_en(linea, "no existe la clave '%.*s' (claves disponibles: %s)",
                 (int)clave->largo, clave->datos, disponibles);
    }
    /* texto.longitud, lista.ordenar...: el nombre del método trae la nativa ligada */
    if (objeto.etiqueta == T_OBJ && indice.etiqueta == T_OBJ && indice.v.obj->tipo == O_TEXTO &&
        (objeto.v.obj->tipo == O_TEXTO || objeto.v.obj->tipo == O_LISTA)) {
        Nativa *metodo = metodo_de_valor(objeto, (Texto *)indice.v.obj);
        if (!metodo)
            error_en(linea, "no existe el método '%.*s' para %s",
                     (int)((Texto *)indice.v.obj)->largo, ((Texto *)indice.v.obj)->datos,
                     nombre_tipo_objeto(objeto.v.obj->tipo));
        PUSH(de_ligada(metodo, objeto));
        SIGUIENTE();
    }
    if (objeto.etiqueta == T_OBJ && objeto.v.obj->tipo == O_LISTA) {
        Lista *l = (Lista *)objeto.v.obj;
        int64_t i = indice_normalizado(indice, l->largo, "una lista", linea);
        if (i < 0 || i >= (int64_t)l->largo) {
            char texto[64];
            snprintf(texto, sizeof(texto), "%lld (lista de %u elementos)", (long long)i, l->largo);
            error_en(linea, "índice fuera de rango: %s", texto);
        }
        PUSH(l->elementos[i]);
        SIGUIENTE();
    }
    if (objeto.etiqueta == T_OBJ && objeto.v.obj->tipo == O_TEXTO) {
        Texto *t = (Texto *)objeto.v.obj;
        uint32_t caracteres = utf8_largo(t->datos, t->largo);
        int64_t i = indice_normalizado(indice, caracteres, "una cadena", linea);
        if (i < 0 || i >= (int64_t)caracteres)
            error_en(linea, "índice fuera de rango: %lld (cadena de %u caracteres)", (long long)i, caracteres);
        uint32_t desde = utf8_byte_de(t->datos, t->largo, (uint32_t)i);
        *vm->sp++ = objeto; /* apoyado en la pila: raíz del GC (t se usa tras asignar) */
        Valor letra = de_texto(nuevo_texto_largo(t->datos + desde, utf8_ancho((unsigned char)t->datos[desde])));
        vm->sp--;
        PUSH(letra);
        SIGUIENTE();
    }
    if (objeto.etiqueta == T_OBJ && objeto.v.obj->tipo == O_INSTANCIA) {
        Instancia *ins = (Instancia *)objeto.v.obj;
        if (indice.etiqueta != T_OBJ || indice.v.obj->tipo != O_TEXTO)
            error_en(linea, "los objetos de '%.*s' solo tienen atributos con nombre",
                     (int)ins->clase->nombre->largo, ins->clase->nombre->datos);
        Texto *clave = (Texto *)indice.v.obj;
        Valor *campo = dicto_buscar(ins->campos, clave);
        if (campo) {
            PUSH(*campo);
            SIGUIENTE();
        }
        Cierre *metodo = buscar_metodo_clase(ins->clase, clave);
        if (metodo) {
            Metodo *ligado = nuevo_objeto(sizeof(Metodo), O_METODO);
            ligado->cierre = metodo;
            ligado->receptor = objeto;
            PUSH(de_objeto((Obj *)ligado));
            SIGUIENTE();
        }
        error_en(linea, "el objeto %.*s no tiene '%.*s'",
                 (int)ins->clase->nombre->largo, ins->clase->nombre->datos,
                 (int)clave->largo, clave->datos);
    }
    {
        char texto[256];
        texto_de(objeto, texto, sizeof(texto));
        error_en(linea, "no se puede indexar '%s'", texto);
    }
    SIGUIENTE();
}
L_INDICE_ASIG: {
    Valor valor = POP();
    Valor indice = POP();
    Valor objeto = POP();
    if (objeto.etiqueta == T_OBJ && objeto.v.obj->tipo == O_LISTA) {
        Lista *l = (Lista *)objeto.v.obj;
        int64_t i = indice_normalizado(indice, l->largo, "una lista",
                                      (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1));
        if (i < 0 || i >= (int64_t)l->largo)
            error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                     "índice fuera de rango: %lld (lista de %u elementos)", (long long)i, l->largo);
        barrera_escritura((Obj *)l);
        l->elementos[i] = valor;
        PUSH(valor);
        SIGUIENTE();
    }
    if (objeto.etiqueta == T_OBJ && objeto.v.obj->tipo == O_DICTO) {
        int linea = (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1);
        if (indice.etiqueta != T_OBJ || indice.v.obj->tipo != O_TEXTO)
            error_en(linea, "la clave de un diccionario debe ser texto");
        dicto_poner((Dicto *)objeto.v.obj, (Texto *)indice.v.obj, valor);
        PUSH(valor);
        SIGUIENTE();
    }
    if (objeto.etiqueta == T_OBJ && objeto.v.obj->tipo == O_INSTANCIA) {
        int linea = (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1);
        if (indice.etiqueta != T_OBJ || indice.v.obj->tipo != O_TEXTO)
            error_en(linea, "los objetos solo tienen atributos con nombre");
        dicto_poner(((Instancia *)objeto.v.obj)->campos, (Texto *)indice.v.obj, valor);
        PUSH(valor);
        SIGUIENTE();
    }
    error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
             "solo se puede asignar por índice en listas y diccionarios");
    SIGUIENTE();
}

L_CIERRE: {
    uint32_t indice = LEER_U32();
    Funcion *f = &vm->funciones[indice];
    Cierre *c = nuevo_objeto(sizeof(Cierre), O_FUNCION);
    c->funcion = f;
    c->n_upvalues = f->n_upvalues;
    c->upvalues = memoria(sizeof(Obj *) * (f->n_upvalues ? f->n_upvalues : 1));
    for (uint32_t i = 0; i < f->n_upvalues; i++) {
        DescUpvalue *d = &f->upvalues[i];
        c->upvalues[i] = d->es_local ? base[d->indice].v.obj : marco->upvalues[d->indice];
    }
    PUSH(de_objeto((Obj *)c));
    SIGUIENTE();
}
L_CREAR_CLASE: {
    uint32_t ci_nombre = LEER_U32();
    uint32_t n = LEER_U32();
    uint32_t *ci_nombres = memoria(sizeof(uint32_t) * (n ? n : 1));
    for (uint32_t i = 0; i < n; i++) ci_nombres[i] = LEER_U32();
    int linea = (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1);
    Valor padre = vm->sp[-1 - (int32_t)n];
    if (padre.etiqueta != T_NULO &&
        !(padre.etiqueta == T_OBJ && padre.v.obj->tipo == O_CLASE))
        error_en(linea, "solo se puede heredar de una clase");
    Clase *cl = nuevo_objeto(sizeof(Clase), O_CLASE);
    cl->nombre = marco->funcion->const_s[ci_nombre];
    cl->padre = padre;
    cl->n_metodos = n;
    cl->nombres_met = memoria(sizeof(Texto *) * (n ? n : 1));
    cl->metodos = memoria(sizeof(Cierre *) * (n ? n : 1));
    for (uint32_t i = 0; i < n; i++) {
        cl->nombres_met[i] = marco->funcion->const_s[ci_nombres[i]];
        cl->metodos[i] = (Cierre *)vm->sp[-((int32_t)n - (int32_t)i)].v.obj;
    }
    vm->bytes_reservados -= sizeof(uint32_t) * (n ? n : 1);
    free(ci_nombres);
    vm->sp -= n + 1;
    PUSH(de_objeto((Obj *)cl));
    SIGUIENTE();
}
L_DEFECTOS: {
    uint32_t minimos = LEER_U32();
    if (vm->marco->n_args < minimos)
        error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                 "la función '%.*s' espera %u argumento(s), recibió %u",
                 (int)marco->funcion->nombre->largo, marco->funcion->nombre->datos,
                 minimos, vm->marco->n_args);
    SIGUIENTE();
}
L_SALTAR_SI_HAY_VALOR: {
    uint32_t slot = LEER_U32();
    int32_t relativo = LEER_I32();
    if (!es_sin_valor(base[slot])) ip += relativo;
    SIGUIENTE();
}
L_CELDA: {
    uint32_t slot = LEER_U32();
    base[slot] = de_objeto((Obj *)nueva_celda(base[slot]));
    SIGUIENTE();
}

L_MANEJAR: {
    /* el compilador parcha este hueco con un salto relativo desde la palabra
     * siguiente (parchar(): destino - (hueco + 1)) */
    int32_t relativo = LEER_I32();
    if (vm->n_manejadores >= 64) error_en(0, "demasiados 'intenta' anidados");
    Maneja *m = &vm->manejadores[vm->n_manejadores++];
    m->marco = vm->marco;
    m->sp = vm->sp;
    m->pc = (uint32_t)(ip - marco->funcion->codigo) + (uint32_t)relativo;
    SIGUIENTE();
}
L_FIN_MANEJAR: {
    if (vm->n_manejadores > 0) vm->n_manejadores -= 1;
    SIGUIENTE();
}
L_ERROR_EN: {
    uint32_t slot = LEER_U32();
    base[slot] = de_texto(nuevo_texto(vm->error));
    SIGUIENTE();
}
L_DICT: {
    uint32_t n = LEER_U32();
    Dicto *d = nuevo_dicto();
    Valor *inicio = vm->sp - 2 * (int32_t)n;
    for (uint32_t i = 0; i < n; i++) {
        Valor clave = inicio[2 * i], valor = inicio[2 * i + 1];
        if (clave.etiqueta != T_OBJ || clave.v.obj->tipo != O_TEXTO) {
            ACTUALIZAR_IP();
            error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                     "la clave de un diccionario debe ser texto");
        }
        dicto_poner(d, (Texto *)clave.v.obj, valor);
    }
    vm->sp -= 2 * n;
    PUSH(de_objeto((Obj *)d));
    quizas_recolectar();
    SIGUIENTE();
}
L_ITER_INIT: {
    uint32_t slot = LEER_U32();
    Valor iterable = vm->sp[-1]; /* se mira sin quitar: raíz del GC mientras
                                  * se construye la copia (puede asignar) */
    Lista *l = NULL;
    Dicto *dicto_origen = NULL;
    Generador *gen_iter = NULL;
    int copia_apoyada = 0;
    if (iterable.etiqueta == T_OBJ && iterable.v.obj->tipo == O_LISTA) {
        l = (Lista *)iterable.v.obj;
    } else if (iterable.etiqueta == T_OBJ && iterable.v.obj->tipo == O_TEXTO) {
        Texto *t = (Texto *)iterable.v.obj;
        l = nueva_lista(t->largo ? t->largo : 1);
        *vm->sp++ = de_lista(l); /* apoyado en la pila: raíz del GC */
        copia_apoyada = 1;
        for (uint32_t i = 0; i < t->largo;) {
            uint32_t ancho = utf8_ancho((unsigned char)t->datos[i]);
            if (i + ancho > t->largo) ancho = t->largo - i;
            lista_agregar(l, de_texto(nuevo_texto_largo(t->datos + i, ancho)));
            i += ancho;
        }
    } else if (iterable.etiqueta == T_OBJ && iterable.v.obj->tipo == O_DICTO) {
        Dicto *d = (Dicto *)iterable.v.obj;
        dicto_origen = d;
        l = nueva_lista(d->largo ? d->largo : 1);
        for (uint32_t i = 0; i < d->largo; i++) lista_agregar(l, de_texto(d->entradas[i].clave));
    } else if (iterable.etiqueta == T_INT) {
        int64_t n = iterable.v.entero;
        l = nueva_lista(n > 0 ? (uint32_t)n : 1);
        for (int64_t i = 1; i <= n; i++) lista_agregar(l, de_entero(i));
    } else if (iterable.etiqueta == T_DBL) {
        int64_t n = (int64_t)iterable.v.decimal;
        l = nueva_lista(n > 0 ? (uint32_t)n : 1);
        for (int64_t i = 1; i <= n; i++) lista_agregar(l, de_entero(i));
    } else if (iterable.etiqueta == T_OBJ && iterable.v.obj->tipo == O_GENERADOR) {
        /* perezoso: cada ITER_NEXT reanuda el generador */
        gen_iter = (Generador *)iterable.v.obj;
    } else {
        char texto[256];
        texto_de(iterable, texto, sizeof(texto));
        error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                 "'para ... en' espera una lista, cadena, diccionario o número, no '%s'", texto);
    }
    if (copia_apoyada) vm->sp--; /* quita la copia apoyada */
    vm->sp--;                    /* quita el iterable */
    Iter *it = nuevo_objeto(sizeof(Iter), O_ITER);
    it->lista = l;
    it->indice = 0;
    it->dicto = dicto_origen;
    it->gen = gen_iter;
    base[slot] = de_objeto((Obj *)it);
    SIGUIENTE();
}
L_ITER_NEXT: {
    uint32_t slot_iter = LEER_U32();
    uint32_t slot_var = LEER_U32();
    int32_t relativo = LEER_I32();
    Iter *it = (Iter *)base[slot_iter].v.obj;
    if (it->gen) {
        if (!gen_reanudar(it->gen)) {
            ip = ip + relativo;
            SIGUIENTE();
        }
        base[slot_var] = it->gen->ultimo_valor;
        SIGUIENTE();
    }
    if (it->indice >= it->lista->largo) {
        ip = ip + relativo;
        SIGUIENTE();
    }
    base[slot_var] = it->lista->elementos[it->indice++];
    SIGUIENTE();
}
L_ITER_NEXT_CELDA: {
    uint32_t slot_iter = LEER_U32();
    uint32_t slot_var = LEER_U32();
    int32_t relativo = LEER_I32();
    Iter *it = (Iter *)base[slot_iter].v.obj;
    if (it->gen) {
        if (!gen_reanudar(it->gen)) {
            ip = ip + relativo;
            SIGUIENTE();
        }
        base[slot_var] = de_objeto((Obj *)nueva_celda(it->gen->ultimo_valor));
        SIGUIENTE();
    }
    if (it->indice >= it->lista->largo) {
        ip = ip + relativo;
        SIGUIENTE();
    }
    base[slot_var] = de_objeto((Obj *)nueva_celda(it->lista->elementos[it->indice++]));
    SIGUIENTE();
}

L_ITER_NEXT_PAR: {
    uint32_t slot_iter = LEER_U32();
    uint32_t slot_a = LEER_U32();
    uint32_t slot_b = LEER_U32();
    int32_t relativo = LEER_I32();
    Iter *it = (Iter *)base[slot_iter].v.obj;
    if (it->gen) {
        if (!gen_reanudar(it->gen)) {
            ip = ip + relativo;
            SIGUIENTE();
        }
        base[slot_a] = de_entero((int64_t)it->indice++);
        base[slot_b] = it->gen->ultimo_valor;
        SIGUIENTE();
    }
    if (it->indice >= it->lista->largo) {
        ip = ip + relativo;
        SIGUIENTE();
    }
    uint32_t idx = it->indice++;
    Valor elemento = it->lista->elementos[idx];
    if (it->dicto) {
        base[slot_a] = elemento;  /* la clave (las claves son la secuencia) */
        Valor *v = dicto_buscar(it->dicto, (Texto *)elemento.v.obj);
        base[slot_b] = v ? *v : de_nulo();
    } else {
        base[slot_a] = de_entero((int64_t)idx);
        base[slot_b] = elemento;
    }
    SIGUIENTE();
}
L_ITER_NEXT_PAR_CELDA: {
    uint32_t slot_iter = LEER_U32();
    uint32_t slot_a = LEER_U32();
    uint32_t slot_b = LEER_U32();
    uint32_t mascara = LEER_U32();
    int32_t relativo = LEER_I32();
    Iter *it = (Iter *)base[slot_iter].v.obj;
    if (it->gen) {
        if (!gen_reanudar(it->gen)) {
            ip = ip + relativo;
            SIGUIENTE();
        }
        base[slot_a] = de_entero((int64_t)it->indice++);
        base[slot_b] = it->gen->ultimo_valor;
        if (mascara & 1) base[slot_a] = de_objeto((Obj *)nueva_celda(base[slot_a]));
        if (mascara & 2) base[slot_b] = de_objeto((Obj *)nueva_celda(base[slot_b]));
        SIGUIENTE();
    }
    if (it->indice >= it->lista->largo) {
        ip = ip + relativo;
        SIGUIENTE();
    }
    uint32_t idx = it->indice++;
    Valor elemento = it->lista->elementos[idx];
    if (it->dicto) {
        base[slot_a] = elemento;
        Valor *v = dicto_buscar(it->dicto, (Texto *)elemento.v.obj);
        base[slot_b] = v ? *v : de_nulo();
    } else {
        base[slot_a] = de_entero((int64_t)idx);
        base[slot_b] = elemento;
    }
    if (mascara & 1) base[slot_a] = de_objeto((Obj *)nueva_celda(base[slot_a]));
    if (mascara & 2) base[slot_b] = de_objeto((Obj *)nueva_celda(base[slot_b]));
    SIGUIENTE();
}
L_DESESTRUCTURAR: {
    uint32_t n = LEER_U32();
    Valor v = POP();
    int linea = (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1);
    if (v.etiqueta != T_OBJ || v.v.obj->tipo != O_LISTA) {
        char texto[512];
        texto_de(v, texto, sizeof(texto));
        error_en(linea, "la desestructuración '[a, b] = ...' espera una lista, no '%s'", texto);
    }
    Lista *l = (Lista *)v.v.obj;
    if (l->largo != n)
        error_en(linea, "la desestructuración esperaba %u valor(es) y recibió %u", n, l->largo);
    for (uint32_t i = 0; i < n; i++) PUSH(l->elementos[i]);
    SIGUIENTE();
}

L_VERIFICAR_TIPO: {
    Texto *tipo = marco->funcion->const_s[LEER_U32()];
    Texto *nombre = marco->funcion->const_s[LEER_U32()];
    Valor v = vm->sp[-1];
    if (!cumple_tipo(v, tipo)) {
        char valor_txt[512];
        texto_de(v, valor_txt, sizeof(valor_txt));
        error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                 "la variable '%.*s' es de tipo %.*s y recibió %s ('%s')",
                 (int)nombre->largo, nombre->datos, (int)tipo->largo, tipo->datos,
                 nombre_tipo_jp(v), valor_txt);
    }
    SIGUIENTE();
}
L_VERIFICAR_ARG: {
    uint32_t slot = LEER_U32();
    Texto *tipo = marco->funcion->const_s[LEER_U32()];
    Texto *nombre = marco->funcion->const_s[LEER_U32()];
    Valor v = base[slot];
    if (!es_sin_valor(v) && !cumple_tipo(v, tipo)) {
        char valor_txt[512];
        texto_de(v, valor_txt, sizeof(valor_txt));
        error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                 "el parámetro '%.*s' de '%.*s' es de tipo %.*s y recibió %s ('%s')",
                 (int)nombre->largo, nombre->datos,
                 (int)marco->funcion->nombre->largo, marco->funcion->nombre->datos,
                 (int)tipo->largo, tipo->datos, nombre_tipo_jp(v), valor_txt);
    }
    SIGUIENTE();
}
L_VERIFICAR_RET: {
    Texto *tipo = marco->funcion->const_s[LEER_U32()];
    Valor v = vm->sp[-1];
    if (!cumple_tipo(v, tipo)) {
        char valor_txt[512];
        texto_de(v, valor_txt, sizeof(valor_txt));
        error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1),
                 "la función '%.*s' debe devolver %.*s y devolvió %s ('%s')",
                 (int)marco->funcion->nombre->largo, marco->funcion->nombre->datos,
                 (int)tipo->largo, tipo->datos, nombre_tipo_jp(v), valor_txt);
    }
    SIGUIENTE();
}

L_IMPORTAR: {
    uint32_t midx = LEER_U32();
    ModuloC *mod = &vm->modulos[midx];
    if (mod->ejecutado) {
        PUSH(mod->cache);
        SIGUIENTE();
    }
    /* primera vez: ejecuta su función principal y congela un
     * diccionario con lo que exporta (como en los motores de Python) */
    Cierre *cierre = nuevo_objeto(sizeof(Cierre), O_FUNCION);
    cierre->funcion = &vm->funciones[mod->funcion];
    cierre->n_upvalues = 0;
    cierre->upvalues = memoria(sizeof(Obj *));
    ACTUALIZAR_IP();
    llamar_valor(de_objeto((Obj *)cierre), 0, NULL);
    Dicto *dict = nuevo_dicto();
    for (uint32_t e = 0; e < mod->n_exp; e++) {
        Global *g = &vm->globales[mod->gbase + mod->exp_gidx[e]];
        if (g->definido) dicto_poner(dict, mod->exp_nombres[e], g->valor);
    }
    mod->cache = de_objeto((Obj *)dict);
    mod->ejecutado = 1;
    PUSH(mod->cache);
    SIGUIENTE();
}

L_LANZAR: {
    Valor v = POP();
    char texto[512];
    texto_de(v, texto, sizeof(texto));
    error_en((int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1), "%s", texto);
    SIGUIENTE();
}

L_RELANZAR: {
    /* el error original sigue guardado: se vuelve a lanzar tal cual,
     * con su mensaje y su línea */
    char texto[sizeof(vm->error)];
    memcpy(texto, vm->error, sizeof(vm->error));
    error_en(vm->linea_error, "%s", texto);
    SIGUIENTE();
}

L_GEN_CREAR: {
    uint32_t argc = LEER_U32();
    Valor callee = vm->sp[-1 - (int32_t)argc];
    int linea = (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1);
    if (callee.etiqueta != T_OBJ || callee.v.obj->tipo != O_FUNCION) {
        char texto[256];
        texto_de(callee, texto, sizeof(texto));
        error_en(linea, "'generar' espera una función con 'producir', no '%s'", texto);
    }
    Cierre *cierre = (Cierre *)callee.v.obj;
    if (!cierre->funcion->es_generador) {
        error_en(linea, "la función '%s' no tiene 'producir': no se puede usar con 'generar'",
                 cierre->funcion->nombre->datos);
    }
    if (argc > cierre->funcion->aridad) {
        error_en(linea, "la función '%s' espera %u argumento(s), recibió %u",
                 cierre->funcion->nombre->datos, cierre->funcion->aridad, argc);
    }
    Generador *g = nuevo_objeto(sizeof(Generador), O_GENERADOR);
    g->funcion = cierre->funcion;
    g->cierre = cierre;
    g->estado = 3;   /* sin arrancar */
    g->tiene_valor = 0;
    g->n_manejadores_guardados = 0;
    g->n_args = argc;
    g->n_pila = argc;
    g->ip_guardado = NULL;
    g->ultimo_valor = de_nulo();
    g->vm = vm;
    for (uint32_t i = 0; i < argc; i++)
        g->pila[i] = vm->sp[(int32_t)i - (int32_t)argc];
    vm->sp -= argc + 1;
    PUSH(de_objeto((Obj *)g));
    SIGUIENTE();
}

L_PRODUCIR: {
    Generador *g = vm->gen_actual;
    int linea = (int)linea_de((uint32_t)(ip - marco->funcion->codigo) - 1);
    if (!g || vm->marco->funcion != g->funcion)
        error_en(linea, "'producir' solo va dentro de la función generadora");
    barrera_escritura((Obj *)g);
    g->ultimo_valor = POP();
    g->ip_guardado = ip;
    size_t n = (size_t)(vm->sp - marco->base);
    if (n > GEN_PILA_MAX)
        error_en(linea, "el generador necesita demasiada pila (%zu ranuras)", n);
    memcpy(g->pila, marco->base, n * sizeof(Valor));
    g->n_pila = (uint32_t)n;
    g->marco_guardado = *vm->marco;
    g->estado = 0;
    g->tiene_valor = 1;
    /* guardar los 'intenta' abiertos dentro del generador (relativos) */
    uint32_t abiertos = vm->n_manejadores - vm->marco->n_manejadores;
    if (abiertos > GEN_MANEJAS_MAX)
        error_en(linea, "demasiados 'intenta' abiertos en el generador");
    for (uint32_t i = 0; i < abiertos; i++) {
        Maneja *m = &vm->manejadores[vm->marco->n_manejadores + i];
        g->manejadores[i].diff_marco = (int32_t)(m->marco - vm->marco);
        g->manejadores[i].offset_sp = (uint32_t)(m->sp - marco->base);
        g->manejadores[i].pc = m->pc;
    }
    g->n_manejadores_guardados = abiertos;
    vm->n_manejadores = vm->marco->n_manejadores;
    vm->ultimo_valor = g->ultimo_valor;
    vm->marco -= 1;
    return;   /* sale del bucle: gen_reanudar devuelve el valor al llamador */
}

L_EXPR_SENT: {
    vm->ultimo_valor = POP();
    SIGUIENTE();
}
L_FIN:
    return;
}

/* El bucle real con el cerrojo de ejecución por lotes. */
static void bucle(uint32_t pc_inicio) {
    run_tomar();
    bucle_interno(pc_inicio);
    run_soltar();
}

/* El 'intenta' vive aquí fuera del bucle: si algo falla en cualquier punto,
 * longjmp vuelve a este setjmp, se restaura el marco y se reentra al bucle
 * justo en el 'atrapa'. Así el bucle caliente no paga ningún setjmp. */
static void ejecutar(Funcion *principal) {
    /* marco del programa principal */
    Valor *base_principal = vm->sp;
    for (uint32_t i = 0; i < principal->n_slots; i++) *vm->sp++ = de_nulo();
    Marco *marco_principal = vm->marco + 1;
    marco_principal->funcion = principal;
    marco_principal->base = base_principal;
    marco_principal->ip = principal->codigo;
    marco_principal->upvalues = NULL;
    marco_principal->n_upvalues = 0;
    marco_principal->n_manejadores = 0;

    /* marca de agua para el recolector: el marco del programa es el actual */
    vm->marco = marco_principal;
    vm->pc_inicio = 0;
    vm->piso_marco = vm->marcos - 1;
    vm->n_niveles = 0;

    uint32_t nivel = vm->n_niveles;
    vm->niveles[nivel].piso = vm->marcos - 1;
    vm->n_niveles = nivel + 1;

    for (;;) {
        if (setjmp(vm->niveles[nivel].salto) != 0) {
            vm->n_niveles = nivel;
            if (vm->n_manejadores == 0) return;   /* error sin 'intenta' */
            Maneja *m = &vm->manejadores[vm->n_manejadores - 1];
            if (m->marco <= vm->niveles[nivel].piso) return;  /* no puede ser */
            vm->n_manejadores -= 1;
            vm->marco = m->marco;
            vm->sp = m->sp;
            vm->pc_inicio = m->pc;
            vm->piso_marco = vm->niveles[nivel].piso;
            vm->n_niveles = nivel + 1;
            vm->error_activo = 0;   /* el 'intenta' lo atrapó: ya no es un fallo */
            continue;
        }
        bucle(vm->pc_inicio);
        vm->n_niveles = nivel;
        return;
    }
}

/* --------------------------------------------------------- diagnóstico */

static void mostrar_info(Funcion *f) {
    printf("JPB1 v1: %u función(es), %u cadena(s), %u global(es), %u bytes de código fuente\n",
           vm->total_funciones, vm->n_cadenas, vm->n_globales, vm->largo_fuente);
    for (uint32_t i = 0; i < vm->total_funciones; i++) {
        printf("  #%u '%s' aridad=%u slots=%u upvalues=%u código=%u B\n", i,
               f[i].nombre->datos, f[i].aridad, f[i].n_slots, f[i].n_upvalues, f[i].largo_codigo);
    }
}

/* ---------------------------------------------------------------- SVG
 * Las mismas primitivas que jp/graficos.py: cada svg_* devuelve texto,
 * crear_svg lo envuelve y guardar_svg lo escribe. Mismo formato de
 * números (entero si cabe, dos decimales si no) y mismo escapado. */

typedef struct { char *datos; size_t usado, capacidad; } Buf;

static void buf_iniciar(Buf *b) {
    b->capacidad = 256;
    b->usado = 0;
    b->datos = memoria(b->capacidad);
    b->datos[0] = '\0';
}

static void buf_bytes(Buf *b, const char *datos, size_t largo) {
    if (b->usado + largo + 1 > b->capacidad) {
        while (b->capacidad < b->usado + largo + 1) b->capacidad *= 2;
        b->datos = realloc(b->datos, b->capacidad);
    }
    memcpy(b->datos + b->usado, datos, largo);
    b->usado += largo;
    b->datos[b->usado] = '\0';
}

static void buf_texto(Buf *b, const char *s) { buf_bytes(b, s, strlen(s)); }

static void buf_escapar(Buf *b, const char *datos, size_t largo) {
    for (size_t i = 0; i < largo; i++) {
        char c = datos[i];
        if (c == '&') buf_texto(b, "&amp;");
        else if (c == '<') buf_texto(b, "&lt;");
        else if (c == '>') buf_texto(b, "&gt;");
        else if (c == '"') buf_texto(b, "&quot;");
        else buf_bytes(b, &c, 1);
    }
}

static Valor buf_a_valor(Buf *b) {
    Texto *t = nuevo_texto_largo(b->datos, (uint32_t)b->usado);
    free(b->datos);
    return de_texto(t);
}

static void svg_num(Valor v, const char *funcion, char *salida, size_t tamano) {
    if (v.etiqueta == T_BOOL || !es_numero(v))
        error_en(0, "%s() espera numeros, ej: %s(10, 20)", funcion, funcion);
    double d = v.etiqueta == T_INT ? (double)v.v.entero : v.v.decimal;
    if (d == floor(d) && fabs(d) < 1e18) {
        snprintf(salida, tamano, "%lld", (long long)d);
        return;
    }
    snprintf(salida, tamano, "%.2f", d);
    char *fin = salida + strlen(salida) - 1;
    while (fin > salida && *fin == '0') *fin-- = '\0';
    if (fin > salida && *fin == '.') *fin = '\0';
}

static Texto *svg_arg_texto(Valor v, const char *funcion, const char *que) {
    if (v.etiqueta != T_OBJ || v.v.obj->tipo != O_TEXTO)
        error_en(0, "%s() espera %s como texto", funcion, que);
    return (Texto *)v.v.obj;
}

/* El color/relleno opcional: o viene en texto, o se usa el de la casa. */
static void buf_opcional(Buf *b, int argc, Valor *args, int pos, const char *defecto,
                         const char *funcion, const char *que) {
    if (argc > pos) {
        Texto *t = svg_arg_texto(args[pos], funcion, que);
        buf_escapar(b, t->datos, t->largo);
    } else {
        buf_escapar(b, defecto, strlen(defecto));
    }
}

static Valor nativa_svg_linea(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc < 4) error_en(0, "svg_linea() espera numeros, ej: svg_linea(10, 20)");
    char x1[64], y1[64], x2[64], y2[64], grosor[64] = "2";
    svg_num(args[0], "svg_linea", x1, sizeof(x1));
    svg_num(args[1], "svg_linea", y1, sizeof(y1));
    svg_num(args[2], "svg_linea", x2, sizeof(x2));
    svg_num(args[3], "svg_linea", y2, sizeof(y2));
    if (argc > 5) svg_num(args[5], "svg_linea", grosor, sizeof(grosor));
    Buf b;
    buf_iniciar(&b);
    buf_texto(&b, "<line x1=\""); buf_texto(&b, x1);
    buf_texto(&b, "\" y1=\""); buf_texto(&b, y1);
    buf_texto(&b, "\" x2=\""); buf_texto(&b, x2);
    buf_texto(&b, "\" y2=\""); buf_texto(&b, y2);
    buf_texto(&b, "\" stroke=\"");
    buf_opcional(&b, argc, args, 4, "black", "svg_linea", "el color");
    buf_texto(&b, "\" stroke-width=\""); buf_texto(&b, grosor);
    buf_texto(&b, "\"/>");
    return buf_a_valor(&b);
}

static Valor nativa_svg_rectangulo(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc < 4) error_en(0, "svg_rectangulo() espera numeros, ej: svg_rectangulo(10, 20)");
    char x[64], y[64], ancho[64], alto[64];
    svg_num(args[0], "svg_rectangulo", x, sizeof(x));
    svg_num(args[1], "svg_rectangulo", y, sizeof(y));
    svg_num(args[2], "svg_rectangulo", ancho, sizeof(ancho));
    svg_num(args[3], "svg_rectangulo", alto, sizeof(alto));
    Buf b;
    buf_iniciar(&b);
    buf_texto(&b, "<rect x=\""); buf_texto(&b, x);
    buf_texto(&b, "\" y=\""); buf_texto(&b, y);
    buf_texto(&b, "\" width=\""); buf_texto(&b, ancho);
    buf_texto(&b, "\" height=\""); buf_texto(&b, alto);
    buf_texto(&b, "\" fill=\"");
    buf_opcional(&b, argc, args, 4, "steelblue", "svg_rectangulo", "el relleno");
    buf_texto(&b, "\"/>");
    return buf_a_valor(&b);
}

static Valor nativa_svg_circulo(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc < 3) error_en(0, "svg_circulo() espera numeros, ej: svg_circulo(10, 20)");
    char cx[64], cy[64], radio[64];
    svg_num(args[0], "svg_circulo", cx, sizeof(cx));
    svg_num(args[1], "svg_circulo", cy, sizeof(cy));
    svg_num(args[2], "svg_circulo", radio, sizeof(radio));
    Buf b;
    buf_iniciar(&b);
    buf_texto(&b, "<circle cx=\""); buf_texto(&b, cx);
    buf_texto(&b, "\" cy=\""); buf_texto(&b, cy);
    buf_texto(&b, "\" r=\""); buf_texto(&b, radio);
    buf_texto(&b, "\" fill=\"");
    buf_opcional(&b, argc, args, 3, "tomato", "svg_circulo", "el relleno");
    buf_texto(&b, "\"/>");
    return buf_a_valor(&b);
}

static Valor nativa_svg_texto(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc < 3) error_en(0, "svg_texto() espera numeros, ej: svg_texto(10, 20)");
    char x[64], y[64], tamano[64] = "14";
    svg_num(args[0], "svg_texto", x, sizeof(x));
    svg_num(args[1], "svg_texto", y, sizeof(y));
    if (argc > 3) svg_num(args[3], "svg_texto", tamano, sizeof(tamano));
    Buf b;
    buf_iniciar(&b);
    buf_texto(&b, "<text x=\""); buf_texto(&b, x);
    buf_texto(&b, "\" y=\""); buf_texto(&b, y);
    buf_texto(&b, "\" font-size=\""); buf_texto(&b, tamano);
    buf_texto(&b, "\" fill=\"");
    buf_opcional(&b, argc, args, 4, "black", "svg_texto", "el color");
    buf_texto(&b, "\" font-family=\"sans-serif\">");
    if (args[2].etiqueta == T_OBJ && args[2].v.obj->tipo == O_TEXTO) {
        Texto *t = (Texto *)args[2].v.obj;
        buf_escapar(&b, t->datos, t->largo);
    } else {
        char crudo[4096];
        texto_de(args[2], crudo, sizeof(crudo));
        buf_escapar(&b, crudo, strlen(crudo));
    }
    buf_texto(&b, "</text>");
    return buf_a_valor(&b);
}

static Valor nativa_svg_lineas(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc < 1 || args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_LISTA ||
        ((Lista *)args[0].v.obj)->largo == 0)
        error_en(0, "svg_lineas() espera una lista de puntos [[x, y], ...] con al menos uno");
    Lista *puntos = (Lista *)args[0].v.obj;
    char grosor[64] = "2";
    if (argc > 2) svg_num(args[2], "svg_lineas", grosor, sizeof(grosor));
    Buf b;
    buf_iniciar(&b);
    buf_texto(&b, "<polyline points=\"");
    for (uint32_t i = 0; i < puntos->largo; i++) {
        Valor p = puntos->elementos[i];
        if (p.etiqueta != T_OBJ || p.v.obj->tipo != O_LISTA || ((Lista *)p.v.obj)->largo != 2)
            error_en(0, "svg_lineas() espera puntos como [x, y]");
        Lista *par = (Lista *)p.v.obj;
        char px[64], py[64];
        svg_num(par->elementos[0], "svg_lineas", px, sizeof(px));
        svg_num(par->elementos[1], "svg_lineas", py, sizeof(py));
        if (i) buf_texto(&b, " ");
        buf_texto(&b, px);
        buf_texto(&b, ",");
        buf_texto(&b, py);
    }
    buf_texto(&b, "\" fill=\"none\" stroke=\"");
    buf_opcional(&b, argc, args, 1, "steelblue", "svg_lineas", "el color");
    buf_texto(&b, "\" stroke-width=\""); buf_texto(&b, grosor);
    buf_texto(&b, "\"/>");
    return buf_a_valor(&b);
}

static Valor nativa_svg_camino(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc < 1) error_en(0, "svg_camino() espera el camino como texto");
    Texto *datos = svg_arg_texto(args[0], "svg_camino", "el camino");
    Buf b;
    buf_iniciar(&b);
    buf_texto(&b, "<path d=\"");
    buf_escapar(&b, datos->datos, datos->largo);
    buf_texto(&b, "\" fill=\"");
    buf_opcional(&b, argc, args, 1, "steelblue", "svg_camino", "el relleno");
    buf_texto(&b, "\"/>");
    return buf_a_valor(&b);
}

static Valor nativa_crear_svg(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc < 3 || args[2].etiqueta != T_OBJ || args[2].v.obj->tipo != O_LISTA)
        error_en(0, "crear_svg() espera la lista de elementos que devuelven las svg_*");
    Lista *elementos = (Lista *)args[2].v.obj;
    for (uint32_t i = 0; i < elementos->largo; i++) {
        Valor e = elementos->elementos[i];
        if (e.etiqueta != T_OBJ || e.v.obj->tipo != O_TEXTO)
            error_en(0, "crear_svg() espera la lista de elementos que devuelven las svg_*");
    }
    char ancho[64], alto[64];
    svg_num(args[0], "crear_svg", ancho, sizeof(ancho));
    svg_num(args[1], "crear_svg", alto, sizeof(alto));
    Texto *fondo = NULL;
    const char *fondo_defecto = "#ffffff";
    if (argc > 3) fondo = svg_arg_texto(args[3], "crear_svg", "el fondo");
    Buf b;
    buf_iniciar(&b);
    buf_texto(&b, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"");
    buf_texto(&b, ancho);
    buf_texto(&b, "\" height=\""); buf_texto(&b, alto);
    buf_texto(&b, "\" viewBox=\"0 0 "); buf_texto(&b, ancho);
    buf_texto(&b, " "); buf_texto(&b, alto);
    buf_texto(&b, "\">");
    if (!fondo || fondo->largo > 0) {
        buf_texto(&b, "\n<rect width=\""); buf_texto(&b, ancho);
        buf_texto(&b, "\" height=\""); buf_texto(&b, alto);
        buf_texto(&b, "\" fill=\"");
        if (fondo) buf_escapar(&b, fondo->datos, fondo->largo);
        else buf_escapar(&b, fondo_defecto, strlen(fondo_defecto));
        buf_texto(&b, "\"/>");
    }
    for (uint32_t i = 0; i < elementos->largo; i++) {
        Texto *e = (Texto *)elementos->elementos[i].v.obj;
        buf_texto(&b, "\n");
        buf_bytes(&b, e->datos, e->largo);
    }
    buf_texto(&b, "\n</svg>");
    return buf_a_valor(&b);
}

static Valor nativa_guardar_svg(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc < 2) error_en(0, "guardar_svg() espera la ruta como texto");
    Texto *ruta = svg_arg_texto(args[0], "guardar_svg", "la ruta");
    Texto *contenido = svg_arg_texto(args[1], "guardar_svg", "el contenido");
    FILE *a = fopen(ruta->datos, "wb");
    if (!a) error_en(0, "guardar_svg() no pudo escribir '%s': %s", ruta->datos, strerror(errno));
    int bien = fwrite(contenido->datos, 1, contenido->largo, a) == contenido->largo;
    fclose(a);
    if (!bien) error_en(0, "guardar_svg() no pudo escribir '%s'", ruta->datos);
    return de_bool(1);
}

/* ----------------------------------------------------------------- CSV
 * Lo mismo que jp/tablas.py: leer_csv/leer_csv_texto dan una lista de
 * diccionarios (la 1ª fila es la cabecera) y escribir_csv/convertir_csv
 * hacen el camino inverso. Los valores se convierten solos:
 * "42" -> 42, "3.5" -> 3.5, "verdadero"/"falso" -> booleano, "" -> nulo. */

static Valor csv_convertir(const char *datos, uint32_t largo) {
    if (largo == 0) return de_nulo();
    if (largo == 9 && memcmp(datos, "verdadero", 9) == 0) return de_bool(1);
    if (largo == 5 && memcmp(datos, "falso", 5) == 0) return de_bool(0);
    char buf[64];
    if (largo < sizeof(buf)) {
        memcpy(buf, datos, largo);
        buf[largo] = '\0';
        char *fin = NULL;
        long long entero = strtoll(buf, &fin, 10);
        if (fin && *fin == '\0' && fin != buf) return de_entero((int64_t)entero);
        double decimal = strtod(buf, &fin);
        if (fin && *fin == '\0' && fin != buf) return de_decimal(decimal);
    }
    return de_texto(nuevo_texto_largo(datos, largo));
}

/* Un campo del CSV: respeta las comillas dobles y el "" de dentro. */
static uint32_t csv_campo(const char *datos, uint32_t largo, uint32_t i, Buf *salida) {
    buf_iniciar(salida);
    if (i < largo && datos[i] == '"') {
        i++;
        while (i < largo) {
            if (datos[i] == '"') {
                if (i + 1 < largo && datos[i + 1] == '"') { buf_bytes(salida, "\"", 1); i += 2; continue; }
                i++;
                break;
            }
            buf_bytes(salida, datos + i, 1);
            i++;
        }
    } else {
        while (i < largo && datos[i] != ',' && datos[i] != '\n' && datos[i] != '\r') {
            buf_bytes(salida, datos + i, 1);
            i++;
        }
    }
    return i;
}

static Valor csv_filas_desde(Texto *texto, const char *origen) {
    const char *datos = texto->datos;
    uint32_t largo = texto->largo, i = 0;
    Lista *cabecera = nueva_lista(8);
    Lista *filas = nueva_lista(8);
    *vm->sp++ = de_lista(filas);   /* apoyados en la pila: raíces del GC */
    *vm->sp++ = de_lista(cabecera);
    int primera = 1;
    while (i <= largo) {
        Lista *celdas = nueva_lista(8);
        *vm->sp++ = de_lista(celdas); /* apoyado en la pila: raíz del GC */
        int vacia = 1;
        for (;;) {
            Buf campo;
            i = csv_campo(datos, largo, i, &campo);
            if (campo.usado) vacia = 0;
            lista_agregar(celdas, de_texto(nuevo_texto_largo(campo.datos, (uint32_t)campo.usado)));
            free(campo.datos);
            if (i < largo && datos[i] == ',') { i++; vacia = 0; continue; }
            break;
        }
        if (i < largo && datos[i] == '\r') i++;
        if (i < largo && datos[i] == '\n') i++;
        else if (i >= largo) i = largo + 1;
        if (vacia && celdas->largo == 1) { vm->sp--; continue; }  /* línea en blanco: se salta */
        if (primera) {
            vm->sp[-1] = de_lista(celdas); /* la cabecera ahora es celdas */
            cabecera = celdas;
            primera = 0;
            continue;
        }
        Dicto *fila = nuevo_dicto();
        *vm->sp++ = de_objeto((Obj *)fila);
        for (uint32_t k = 0; k < cabecera->largo; k++) {
            Texto *clave = (Texto *)cabecera->elementos[k].v.obj;
            if (k < celdas->largo) {
                Texto *celda = (Texto *)celdas->elementos[k].v.obj;
                dicto_poner(fila, clave, csv_convertir(celda->datos, celda->largo));
            } else {
                dicto_poner(fila, clave, de_nulo());
            }
        }
        lista_agregar(filas, de_objeto((Obj *)fila));
        vm->sp -= 2; /* quita fila y celdas */
    }
    if (primera) error_en(0, "%s: el CSV está vacío", origen);
    vm->sp -= 2;
    return de_lista(filas);
}

/* Una celda al escribir: nulo -> "", booleanos en español, lo demás como texto. */
static void csv_celda(Buf *b, Valor v) {
    char crudo[4096];
    const char *datos;
    uint32_t largo;
    if (v.etiqueta == T_NULO) { datos = ""; largo = 0; }
    else if (v.etiqueta == T_OBJ && v.v.obj->tipo == O_TEXTO) {
        datos = ((Texto *)v.v.obj)->datos;
        largo = ((Texto *)v.v.obj)->largo;
    } else {
        texto_de(v, crudo, sizeof(crudo));
        datos = crudo;
        largo = (uint32_t)strlen(crudo);
    }
    int comillas = 0;
    for (uint32_t i = 0; i < largo; i++)
        if (datos[i] == ',' || datos[i] == '"' || datos[i] == '\n' || datos[i] == '\r') comillas = 1;
    if (!comillas) { buf_bytes(b, datos, largo); return; }
    buf_bytes(b, "\"", 1);
    for (uint32_t i = 0; i < largo; i++) {
        if (datos[i] == '"') buf_bytes(b, "\"\"", 2);
        else buf_bytes(b, datos + i, 1);
    }
    buf_bytes(b, "\"", 1);
}

static Valor csv_texto_desde(Valor filas_v, const char *quien) {
    if (filas_v.etiqueta != T_OBJ || filas_v.v.obj->tipo != O_LISTA ||
        ((Lista *)filas_v.v.obj)->largo == 0)
        error_en(0, "%s esperan una lista de diccionarios", quien);
    Lista *filas = (Lista *)filas_v.v.obj;
    for (uint32_t i = 0; i < filas->largo; i++)
        if (filas->elementos[i].etiqueta != T_OBJ || filas->elementos[i].v.obj->tipo != O_DICTO)
            error_en(0, "%s esperan una lista de diccionarios", quien);

    /* La cabecera es la unión de las claves, en orden de aparición. */
    Lista *cabecera = nueva_lista(8);
    for (uint32_t i = 0; i < filas->largo; i++) {
        Dicto *d = (Dicto *)filas->elementos[i].v.obj;
        for (uint32_t k = 0; k < d->largo; k++) {
            Texto *clave = d->entradas[k].clave;
            int vista = 0;
            for (uint32_t j = 0; j < cabecera->largo; j++)
                if (textos_iguales((Texto *)cabecera->elementos[j].v.obj, clave)) vista = 1;
            if (!vista) lista_agregar(cabecera, de_texto(clave));
        }
    }
    Buf b;
    buf_iniciar(&b);
    for (uint32_t k = 0; k < cabecera->largo; k++) {
        if (k) buf_bytes(&b, ",", 1);
        csv_celda(&b, cabecera->elementos[k]);
    }
    buf_bytes(&b, "\n", 1);
    for (uint32_t i = 0; i < filas->largo; i++) {
        Dicto *d = (Dicto *)filas->elementos[i].v.obj;
        for (uint32_t k = 0; k < cabecera->largo; k++) {
            if (k) buf_bytes(&b, ",", 1);
            Valor *guardado = dicto_buscar(d, (Texto *)cabecera->elementos[k].v.obj);
            csv_celda(&b, guardado ? *guardado : de_nulo());
        }
        buf_bytes(&b, "\n", 1);
    }
    return buf_a_valor(&b);
}

static Valor nativa_leer_csv(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    Texto *ruta = ruta_de(args[0]);
    Valor contenido = nativa_leer_archivo(v, 1, args);
    char origen[512];
    snprintf(origen, sizeof(origen), "leer_csv('%.*s')", (int)ruta->largo, ruta->datos);
    return csv_filas_desde((Texto *)contenido.v.obj, origen);
}

static Valor nativa_leer_csv_texto(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    if (args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TEXTO)
        error_en(0, "leer_csv_texto() espera el CSV en texto");
    return csv_filas_desde((Texto *)args[0].v.obj, "leer_csv_texto()");
}

static Valor nativa_escribir_csv(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    Texto *ruta = ruta_de(args[0]);
    Valor texto = csv_texto_desde(args[1], "escribir_csv()/convertir_csv()");
    FILE *a = fopen(ruta->datos, "wb");
    if (!a) error_en(0, "no se pudo escribir %s: %s", ruta->datos, strerror(errno));
    Texto *t = (Texto *)texto.v.obj;
    int bien = fwrite(t->datos, 1, t->largo, a) == t->largo;
    fclose(a);
    if (!bien) error_en(0, "no se pudo escribir %s", ruta->datos);
    return de_bool(1);
}

static Valor nativa_convertir_csv(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    return csv_texto_desde(args[0], "escribir_csv()/convertir_csv()");
}

/* plataforma(): como platform.system() de Python. */
static Valor nativa_plataforma(VM *v, int argc, Valor *args) {
    (void)v; (void)argc; (void)args;
#if defined(_WIN32)
    return de_texto(nuevo_texto("Windows"));
#elif defined(__APPLE__)
    return de_texto(nuevo_texto("Darwin"));
#elif defined(__linux__)
    return de_texto(nuevo_texto("Linux"));
#else
    return de_texto(nuevo_texto(""));
#endif
}

/* ----------------------------------------------------- HTTP (via curl)
 * Cliente HTTP básico usando curl del sistema. */
static Valor nativa_http_get(VM *v, int argc, Valor *args) {
    if (argc < 1 || args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TEXTO)
        error_en(0, "http_get(url) espera un texto");
    Texto *url = (Texto *)args[0].v.obj;
    char comando[4096];
    snprintf(comando, sizeof comando, "curl -s -L '%s' 2>/dev/null", url->datos);
    run_soltar();   /* curl puede tardar: que otros corran mientras */
    FILE *f = popen(comando, "r");
    if (!f) error_en(0, "http_get: no se pudo ejecutar curl");
    char *buf = NULL;
    size_t len = 0, cap = 0;
    char chunk[4096];
    while (fgets(chunk, sizeof chunk, f)) {
        size_t cl = strlen(chunk);
        if (len + cl + 1 > cap) {
            cap = cap ? cap * 2 : 8192;
            while (cap < len + cl + 1) cap *= 2;
            buf = realloc(buf, cap);
        }
        memcpy(buf + len, chunk, cl);
        len += cl;
    }
    pclose(f);
    run_tomar();
    if (len == 0) {
        if (buf) free(buf);
        return de_texto(nuevo_texto(""));
    }
    buf[len] = '\0';
    Texto *resultado = nuevo_texto_largo(buf, (uint32_t)len);
    free(buf);
    return de_texto(resultado);
}

static Valor nativa_http_post(VM *v, int argc, Valor *args) {
    if (argc < 2 || args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TEXTO)
        error_en(0, "http_post(url, body) espera texto, texto");
    Texto *url = (Texto *)args[0].v.obj;
    Texto *body = (Texto *)args[1].v.obj;
    char comando[8192];
    snprintf(comando, sizeof comando, "curl -s -L -X POST -d '%s' '%s' 2>/dev/null", body->datos, url->datos);
    run_soltar();   /* curl puede tardar: que otros corran mientras */
    FILE *f = popen(comando, "r");
    if (!f) error_en(0, "http_post: no se pudo ejecutar curl");
    char *buf = NULL;
    size_t len = 0, cap = 0;
    char chunk[4096];
    while (fgets(chunk, sizeof chunk, f)) {
        size_t cl = strlen(chunk);
        if (len + cl + 1 > cap) {
            cap = cap ? cap * 2 : 8192;
            while (cap < len + cl + 1) cap *= 2;
            buf = realloc(buf, cap);
        }
        memcpy(buf + len, chunk, cl);
        len += cl;
    }
    pclose(f);
    run_tomar();
    if (len == 0) {
        if (buf) free(buf);
        return de_texto(nuevo_texto(""));
    }
    buf[len] = '\0';
    Texto *resultado = nuevo_texto_largo(buf, (uint32_t)len);
    free(buf);
    return de_texto(resultado);
}

/* ----------------------------------------------------- Patrones (regex)
 * Un motor de retroceso propio, sin dependencias, con el subconjunto que
 * usa JP: literales, `.`, clases `[a-z0-9_-]` con rangos y negación,
 * `\d \w \s` (y sus mayúsculas), escapes, grupos `( )` con captura,
 * alternativas `|`, los cuantificadores codiciosos `* + ?` y los
 * anclajes `^` y `$`. Mismos nombres y mismos resultados que
 * jp/patrones.py para estos patrones. */

#define RE_GRUPOS_MAX 9

typedef struct NodoRe NodoRe;
typedef struct AltRe AltRe;

struct NodoRe {
    int tipo;                     /* RE_* de abajo */
    unsigned char conjunto[32];   /* clases y literales: mapa de bits */
    AltRe *alternativas;          /* RE_GRUPO */
    int captura;                  /* número de grupo, o -1 */
    char cuant;                   /* 0, '*', '+', '?' */
    NodoRe *sig;
};

enum { RE_CONJUNTO, RE_CUALQUIERA, RE_GRUPO, RE_INICIO, RE_FIN };

struct AltRe {
    NodoRe **ramas;
    uint32_t n, capacidad;
};

typedef struct { const char *p, *fin; int capturas; const char *patron; } LectorRe;

static void re_marcar(unsigned char *c, unsigned char b) { c[b >> 3] |= (unsigned char)(1u << (b & 7)); }
static int re_tiene(const unsigned char *c, unsigned char b) { return (c[b >> 3] >> (b & 7)) & 1; }

static void re_clase_nombrada(unsigned char *conjunto, char cual) {
    int invertir = cual == 'D' || cual == 'W' || cual == 'S';
    char base = invertir ? (char)(cual + 32) : cual;
    unsigned char temporal[32] = {0};
    for (int b = 0; b < 256; b++) {
        int dentro = 0;
        if (base == 'd') dentro = b >= '0' && b <= '9';
        else if (base == 'w') dentro = isalnum(b) || b == '_' || b >= 0x80;
        else if (base == 's') dentro = b == ' ' || b == '\t' || b == '\n' || b == '\r' || b == '\f' || b == '\v';
        if (dentro) re_marcar(temporal, (unsigned char)b);
    }
    for (int i = 0; i < 32; i++) conjunto[i] |= invertir ? (unsigned char)~temporal[i] : temporal[i];
}

static unsigned char re_escape(char c) {
    switch (c) {
        case 'n': return '\n';
        case 't': return '\t';
        case 'r': return '\r';
        default: return (unsigned char)c;
    }
}

static AltRe *re_alternativas(LectorRe *ps, int dentro);

static NodoRe *re_nuevo(int tipo) {
    NodoRe *n = memoria(sizeof(NodoRe));
    memset(n, 0, sizeof(NodoRe));
    n->tipo = tipo;
    n->captura = -1;
    return n;
}

static NodoRe *re_atomo(LectorRe *ps) {
    char c = *ps->p;
    if (c == '(') {
        ps->p++;
        NodoRe *n = re_nuevo(RE_GRUPO);
        if (ps->p + 1 < ps->fin && ps->p[0] == '?' && ps->p[1] == ':') ps->p += 2;
        else if (ps->capturas < RE_GRUPOS_MAX) n->captura = ps->capturas++;
        n->alternativas = re_alternativas(ps, 1);
        if (ps->p >= ps->fin || *ps->p != ')')
            error_en(0, "patrón no válido: falta un ')' (en '%s')", ps->patron);
        ps->p++;
        return n;
    }
    if (c == '[') {
        ps->p++;
        NodoRe *n = re_nuevo(RE_CONJUNTO);
        int invertir = 0;
        if (ps->p < ps->fin && *ps->p == '^') { invertir = 1; ps->p++; }
        int primero = 1;
        while (ps->p < ps->fin && (*ps->p != ']' || primero)) {
            primero = 0;
            if (*ps->p == '\\' && ps->p + 1 < ps->fin) {
                char e = ps->p[1];
                ps->p += 2;
                if (strchr("dwsDWS", e)) { re_clase_nombrada(n->conjunto, e); continue; }
                re_marcar(n->conjunto, re_escape(e));
                continue;
            }
            unsigned char desde = (unsigned char)*ps->p++;
            if (ps->p + 1 < ps->fin && *ps->p == '-' && ps->p[1] != ']') {
                unsigned char hasta = (unsigned char)ps->p[1];
                ps->p += 2;
                for (int b = desde; b <= (int)hasta; b++) re_marcar(n->conjunto, (unsigned char)b);
                continue;
            }
            re_marcar(n->conjunto, desde);
        }
        if (ps->p >= ps->fin || *ps->p != ']')
            error_en(0, "patrón no válido: falta un ']' (en '%s')", ps->patron);
        ps->p++;
        if (invertir) for (int i = 0; i < 32; i++) n->conjunto[i] = (unsigned char)~n->conjunto[i];
        return n;
    }
    if (c == '.') { ps->p++; return re_nuevo(RE_CUALQUIERA); }
    if (c == '^') { ps->p++; return re_nuevo(RE_INICIO); }
    if (c == '$') { ps->p++; return re_nuevo(RE_FIN); }
    if (c == '*' || c == '+' || c == '?')
        error_en(0, "patrón no válido: nothing to repeat (en '%s')", ps->patron);
    NodoRe *n = re_nuevo(RE_CONJUNTO);
    if (c == '\\') {
        if (ps->p + 1 >= ps->fin) error_en(0, "patrón no válido: bad escape (en '%s')", ps->patron);
        char e = ps->p[1];
        ps->p += 2;
        if (strchr("dwsDWS", e)) re_clase_nombrada(n->conjunto, e);
        else re_marcar(n->conjunto, re_escape(e));
        return n;
    }
    ps->p++;
    re_marcar(n->conjunto, (unsigned char)c);
    return n;
}

static AltRe *re_alternativas(LectorRe *ps, int dentro) {
    AltRe *alt = memoria(sizeof(AltRe));
    alt->capacidad = 2;
    alt->n = 0;
    alt->ramas = memoria(sizeof(NodoRe *) * alt->capacidad);
    for (;;) {
        NodoRe *primera = NULL, *ultima = NULL;
        while (ps->p < ps->fin && *ps->p != '|' && !(dentro && *ps->p == ')')) {
            NodoRe *n = re_atomo(ps);
            if (ps->p < ps->fin && (*ps->p == '*' || *ps->p == '+' || *ps->p == '?')) n->cuant = *ps->p++;
            if (ultima) ultima->sig = n;
            else primera = n;
            ultima = n;
        }
        if (alt->n == alt->capacidad) {
            alt->capacidad *= 2;
            alt->ramas = realloc(alt->ramas, sizeof(NodoRe *) * alt->capacidad);
        }
        alt->ramas[alt->n++] = primera;   /* NULL = rama vacía, coincide sin consumir */
        if (ps->p < ps->fin && *ps->p == '|') { ps->p++; continue; }
        break;
    }
    return alt;
}

typedef struct ContRe {
    NodoRe *nodo;
    NodoRe *bucle;         /* si no es NULL: este grupo puede dar otra vuelta */
    uint32_t pos_bucle;
    int captura;
    uint32_t pos_captura;
    struct ContRe *sig;
} ContRe;

typedef struct {
    const char *texto;
    uint32_t largo;
    uint32_t ini[RE_GRUPOS_MAX], fin[RE_GRUPOS_MAX];
    int hay[RE_GRUPOS_MAX];
    int exigir_fin;
} EstadoRe;

static int re_nodo(NodoRe *n, ContRe *k, uint32_t pos, uint32_t *fin, EstadoRe *e);

/* Una vuelta del grupo: al terminar, el continuador decide si hay otra. */
static int re_grupo_vuelta(NodoRe *g, ContRe *k, uint32_t pos, uint32_t *fin, EstadoRe *e) {
    ContRe bucle = {NULL, g, pos, g->captura, pos, k};
    for (uint32_t i = 0; i < g->alternativas->n; i++)
        if (re_nodo(g->alternativas->ramas[i], &bucle, pos, fin, e)) return 1;
    return 0;
}

/* Un solo carácter del texto contra un nodo simple. */
static int re_uno(NodoRe *n, uint32_t pos, uint32_t *avance, EstadoRe *e) {
    if (pos >= e->largo) return 0;
    unsigned char b = (unsigned char)e->texto[pos];
    if (n->tipo == RE_CUALQUIERA) {
        if (b == '\n') return 0;
        *avance = utf8_ancho(b);
        if (pos + *avance > e->largo) *avance = 1;
        return 1;
    }
    if (!re_tiene(n->conjunto, b)) return 0;
    *avance = 1;
    return 1;
}

static int re_repetir_simple(NodoRe *n, ContRe *k, uint32_t pos, uint32_t *fin, EstadoRe *e) {
    uint32_t avance = 0;
    if (re_uno(n, pos, &avance, e) && re_repetir_simple(n, k, pos + avance, fin, e)) return 1;
    return re_nodo(n->sig, k, pos, fin, e);
}

static int re_nodo(NodoRe *n, ContRe *k, uint32_t pos, uint32_t *fin, EstadoRe *e) {
    if (!n) {
        if (!k) {
            if (e->exigir_fin && pos != e->largo) return 0;
            *fin = pos;
            return 1;
        }
        if (k->captura >= 0) {
            e->ini[k->captura] = k->pos_captura;
            e->fin[k->captura] = pos;
            e->hay[k->captura] = 1;
        }
        if (k->bucle) {
            NodoRe *g = k->bucle;
            if (pos != k->pos_bucle && re_grupo_vuelta(g, k->sig, pos, fin, e)) return 1;
            return re_nodo(g->sig, k->sig, pos, fin, e);
        }
        return re_nodo(k->nodo, k->sig, pos, fin, e);
    }
    if (n->tipo == RE_INICIO) return pos == 0 ? re_nodo(n->sig, k, pos, fin, e) : 0;
    if (n->tipo == RE_FIN) return pos == e->largo ? re_nodo(n->sig, k, pos, fin, e) : 0;
    if (n->tipo == RE_GRUPO) {
        if (n->cuant == '*') {
            if (re_grupo_vuelta(n, k, pos, fin, e)) return 1;
            return re_nodo(n->sig, k, pos, fin, e);
        }
        if (n->cuant == '+') return re_grupo_vuelta(n, k, pos, fin, e);
        ContRe seguir = {n->sig, NULL, 0, n->captura, pos, k};
        for (uint32_t i = 0; i < n->alternativas->n; i++)
            if (re_nodo(n->alternativas->ramas[i], &seguir, pos, fin, e)) return 1;
        if (n->cuant == '?') return re_nodo(n->sig, k, pos, fin, e);
        return 0;
    }
    uint32_t avance = 0;
    if (n->cuant == '*') return re_repetir_simple(n, k, pos, fin, e);
    if (n->cuant == '+') {
        if (!re_uno(n, pos, &avance, e)) return 0;
        return re_repetir_simple(n, k, pos + avance, fin, e);
    }
    if (n->cuant == '?') {
        if (re_uno(n, pos, &avance, e) && re_nodo(n->sig, k, pos + avance, fin, e)) return 1;
        return re_nodo(n->sig, k, pos, fin, e);
    }
    if (!re_uno(n, pos, &avance, e)) return 0;
    return re_nodo(n->sig, k, pos + avance, fin, e);
}

static AltRe *re_compilar(Valor v) {
    if (v.etiqueta != T_OBJ || v.v.obj->tipo != O_TEXTO)
        error_en(0, "el patrón debe ser texto, ej: '[0-9]+'");
    Texto *t = (Texto *)v.v.obj;
    LectorRe ps = {t->datos, t->datos + t->largo, 0, t->datos};
    AltRe *alt = re_alternativas(&ps, 0);
    if (ps.p != ps.fin) error_en(0, "patrón no válido: unbalanced parenthesis (en '%s')", t->datos);
    return alt;
}

static Texto *re_texto_arg(Valor v, const char *nombre) {
    if (v.etiqueta != T_OBJ || v.v.obj->tipo != O_TEXTO) error_en(0, "%s espera texto", nombre);
    return (Texto *)v.v.obj;
}

/* Busca desde `desde`; devuelve 1 y deja inicio/fin en bytes. */
static int re_buscar(AltRe *alt, Texto *texto, uint32_t desde, int exigir_fin,
                     uint32_t *ini_salida, uint32_t *fin_salida, EstadoRe *estado) {
    for (uint32_t inicio = desde; inicio <= texto->largo; inicio++) {
        EstadoRe e;
        memset(&e, 0, sizeof(e));
        e.texto = texto->datos;
        e.largo = texto->largo;
        e.exigir_fin = exigir_fin;
        uint32_t fin = 0;
        for (uint32_t i = 0; i < alt->n; i++) {
            if (re_nodo(alt->ramas[i], NULL, inicio, &fin, &e)) {
                *ini_salida = inicio;
                *fin_salida = fin;
                if (estado) *estado = e;
                return 1;
            }
        }
        if (exigir_fin) return 0;   /* fullmatch: solo desde el principio */
    }
    return 0;
}

static Valor nativa_buscar_patron(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    AltRe *alt = re_compilar(args[0]);
    Texto *texto = re_texto_arg(args[1], "buscar_patron()");
    uint32_t ini = 0, fin = 0;
    EstadoRe e;
    if (!re_buscar(alt, texto, 0, 0, &ini, &fin, &e)) return de_nulo();
    Dicto *d = nuevo_dicto();
    *vm->sp++ = de_objeto((Obj *)d); /* apoyado en la pila: raíz del GC */
    dicto_poner(d, nuevo_texto("texto"), de_texto(nuevo_texto_largo(texto->datos + ini, fin - ini)));
    dicto_poner(d, nuevo_texto("inicio"), de_entero(utf8_caracter_de(texto->datos, ini)));
    dicto_poner(d, nuevo_texto("fin"), de_entero(utf8_caracter_de(texto->datos, fin)));
    Lista *grupos = nueva_lista(4);
    *vm->sp++ = de_lista(grupos);
    for (int g = 0; g < RE_GRUPOS_MAX; g++) {
        if (!e.hay[g]) continue;
        lista_agregar(grupos, de_texto(nuevo_texto_largo(texto->datos + e.ini[g], e.fin[g] - e.ini[g])));
    }
    dicto_poner(d, nuevo_texto("grupos"), de_lista(grupos));
    vm->sp -= 2;
    return de_objeto((Obj *)d);
}

static Valor nativa_coincide_patron(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    AltRe *alt = re_compilar(args[0]);
    Texto *texto = re_texto_arg(args[1], "coincide_patron()");
    uint32_t ini = 0, fin = 0;
    return de_bool(re_buscar(alt, texto, 0, 1, &ini, &fin, NULL));
}

static Valor nativa_encontrar_patrones(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    AltRe *alt = re_compilar(args[0]);
    Texto *texto = re_texto_arg(args[1], "encontrar_patrones()");
    Lista *l = nueva_lista(8);
    *vm->sp++ = de_lista(l); /* apoyado en la pila: raíz del GC */
    uint32_t desde = 0, ini = 0, fin = 0;
    while (desde <= texto->largo && re_buscar(alt, texto, desde, 0, &ini, &fin, NULL)) {
        lista_agregar(l, de_texto(nuevo_texto_largo(texto->datos + ini, fin - ini)));
        desde = fin > ini ? fin : fin + 1;
    }
    vm->sp--;
    return de_lista(l);
}

static Valor nativa_reemplazar_patron(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    AltRe *alt = re_compilar(args[0]);
    Texto *texto = re_texto_arg(args[1], "reemplazar_patron()");
    Texto *cambio = re_texto_arg(args[2], "reemplazar_patron()");
    Buf b;
    buf_iniciar(&b);
    uint32_t desde = 0, ini = 0, fin = 0;
    while (desde <= texto->largo && re_buscar(alt, texto, desde, 0, &ini, &fin, NULL)) {
        buf_bytes(&b, texto->datos + desde, ini - desde);
        buf_bytes(&b, cambio->datos, cambio->largo);
        if (fin > ini) desde = fin;
        else {
            if (ini < texto->largo) buf_bytes(&b, texto->datos + ini, 1);
            desde = ini + 1;
        }
    }
    if (desde < texto->largo) buf_bytes(&b, texto->datos + desde, texto->largo - desde);
    return buf_a_valor(&b);
}

static Valor nativa_separar_patron(VM *v, int argc, Valor *args) {
    (void)v; (void)argc;
    AltRe *alt = re_compilar(args[0]);
    Texto *texto = re_texto_arg(args[1], "separar_patron()");
    Lista *l = nueva_lista(8);
    *vm->sp++ = de_lista(l); /* apoyado en la pila: raíz del GC */
    uint32_t desde = 0, cursor = 0, ini = 0, fin = 0;
    while (cursor <= texto->largo && re_buscar(alt, texto, cursor, 0, &ini, &fin, NULL)) {
        if (fin == ini) { cursor = ini + 1; continue; }  /* como re.split: ignora los vacíos */
        lista_agregar(l, de_texto(nuevo_texto_largo(texto->datos + desde, ini - desde)));
        desde = cursor = fin;
    }
    lista_agregar(l, de_texto(nuevo_texto_largo(texto->datos + desde, texto->largo - desde)));
    vm->sp--;
    return de_lista(l);
}

/* Un programa compilado a binario puede traer su bytecode pegado dentro:
 * el generador escribe otro .c con estos dos símbolos y se enlaza con este
 * archivo. Si no están, el símbolo queda en NULL y se usa el archivo. */
extern const unsigned char jp_chunk_embebido[] __attribute__((weak));
extern const unsigned long jp_chunk_largo __attribute__((weak));

/* ¿La ruta es código fuente JP (se compila aquí mismo) o bytecode .jpb? */
static int es_fuente_jp(const char *ruta) {
    size_t largo = strlen(ruta);
    return largo >= 3 && strcmp(ruta + largo - 3, ".jp") == 0;
}

static char *leer_fuente(const char *ruta, size_t *largo) {
    FILE *archivo = fopen(ruta, "rb");
    if (!archivo) return NULL;
    if (fseek(archivo, 0, SEEK_END) != 0) {
        fclose(archivo);
        return NULL;
    }
    long tamano = ftell(archivo);
    if (tamano < 0) {
        fclose(archivo);
        return NULL;
    }
    rewind(archivo);
    char *datos = (char *)malloc((size_t)tamano + 1);
    if (!datos) {
        fclose(archivo);
        return NULL;
    }
    size_t leidos = fread(datos, 1, (size_t)tamano, archivo);
    fclose(archivo);
    datos[leidos] = '\0';
    *largo = leidos;
    return datos;
}

static void instalar_nativas_estandar(JP_VM *v);

/* ============================================================ API PUBLICA */

static _Thread_local char jp_hilo_marca;

/* Valida UTF-8 (incluye rechazo de sobrelongos, surrogados y puntos > U+10FFFF). */
static int utf8_valido(const char *datos, size_t largo) {
    size_t i = 0;
    while (i < largo) {
        unsigned char c = (unsigned char)datos[i];
        if (c < 0x80) { i += 1; continue; }
        int n = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) { n = 1; cp = c & 0x1Fu; }
        else if ((c & 0xF0) == 0xE0) { n = 2; cp = c & 0x0Fu; }
        else if ((c & 0xF8) == 0xF0) { n = 3; cp = c & 0x07u; }
        else return 0;
        if (i + (size_t)n >= largo) return 0;
        for (int k = 1; k <= n; k++) {
            unsigned char cc = (unsigned char)datos[i + (size_t)k];
            if ((cc & 0xC0) != 0x80) return 0;
            cp = (cp << 6) | (uint32_t)(cc & 0x3Fu);
        }
        if (n == 1 && cp < 0x80u) return 0;
        if (n == 2 && cp < 0x800u) return 0;
        if (n == 3 && cp < 0x10000u) return 0;
        if (cp > 0x10FFFFu) return 0;
        if (cp >= 0xD800u && cp <= 0xDFFFu) return 0;
        i += (size_t)n + 1;
    }
    return 1;
}

static JP_Status jp_error_ruta(JP_VM *v, JP_Error *error, JP_Status est,
                               const char *formato, ...) {
    char mensaje[JP_ERROR_MESSAGE_MAX];
    va_list ap;
    va_start(ap, formato);
    vsnprintf(mensaje, sizeof(mensaje), formato, ap);
    va_end(ap);
    if (error) {
        error->code = (int32_t)est;
        error->line = v ? (uint32_t)v->linea_error : 0u;
        error->column = 0u;
        snprintf(error->message, JP_ERROR_MESSAGE_MAX, "%s", mensaje);
    }
    return est;
}

uint32_t jp_api_version(void) { return JP_API_VERSION; }

const char *jp_runtime_version(void) { return "1.38.0"; }

uint32_t jp_runtime_capabilities(void) {
    return JP_CAP_MULTI_VM | JP_CAP_BYTECODE | JP_CAP_HOST_FUNCTIONS |
           JP_CAP_FFI | JP_CAP_VALUE_HANDLES;
}

JP_Status jp_vm_create(JP_VM **out_vm, JP_Error *error) {
    if (!out_vm) return jp_error_ruta(NULL, error, JP_ERROR_ARGUMENT, "jp_vm_create: se esperaba un puntero de salida");
    *out_vm = NULL;
    JP_VM *v = (JP_VM *)calloc(1, sizeof(JP_VM));
    if (!v) return jp_error_ruta(NULL, error, JP_ERROR_MEMORY, "jp_vm_create: sin memoria");
    v->sp = v->pila;
    v->marco = v->marcos - 1;
    v->marcos[0].funcion = NULL;
    v->marcos[0].base = NULL;
    v->marcos[0].ip = NULL;
    v->marcos[0].upvalues = NULL;
    v->marcos[0].n_upvalues = 0;
    v->marcos[0].n_manejadores = 0;
    v->marcos[0].n_args = 0;
    v->centinela_defecto.tipo = 250;
    v->centinela_defecto.marcado = 0;
    v->centinela_defecto.siguiente = NULL;
    v->globales = (Global *)calloc(GLOBALES_MAX, sizeof(Global));
    if (!v->globales) { free(v); *out_vm = NULL; return JP_ERROR_MEMORY; }
    v->semilla = (uint64_t)0x9E3779B97F4A7C15ULL;
    v->umbral_gc = 8u * 1024u * 1024u;
    v->bytes_jovenes = 0;
    v->umbral_joven = 1024u * 1024u;
    v->objetos_viejos = NULL;
    v->n_recordados = 0;
    v->hilo_dueno = (uintptr_t)&jp_hilo_marca;
    vm = v;
    *out_vm = v;
    return JP_OK;
}

void jp_vm_destroy(JP_VM *v) {
    if (!v) return;
    vm = v;
    for (uint32_t i = 0; i < v->n_anfitriones; i++) {
        if (v->anfitriones[i].finalizador) v->anfitriones[i].finalizador(v->anfitriones[i].contexto);
    }
    while (v->manejadores_valor) {
        JP_Value *s = v->manejadores_valor->siguiente;
        handle_liberar(v, v->manejadores_valor);
        v->manejadores_valor = s;
    }
    for (int i = (int)v->n_bibliotecas_ffi - 1; i >= 0; i--) {
        void *manejador = v->bibliotecas_ffi[i].manejador;
#if defined(_WIN32)
        // LoadLibrary: Release
#else
        dlclose(manejador);
#endif
    }
    v->n_bibliotecas_ffi = 0;
    /* Objetos, programa, stacks y estado. */
    {
        for (int pasada = 0; pasada < 2; pasada++) {
        Obj *obj = pasada == 0 ? v->objetos : v->objetos_viejos;
        while (obj) {
            Obj *siguiente = obj->siguiente;
            switch (obj->tipo) {
            case O_TEXTO: { Texto *t = (Texto *)obj; free(t->datos); break; }
            case O_LISTA: { Lista *l = (Lista *)obj; free(l->elementos); break; }
            case O_DICTO: { Dicto *d = (Dicto *)obj; free(d->entradas); free(d->indice); break; }
            case O_FUNCION: { Cierre *c = (Cierre *)obj; free(c->upvalues); break; }
            case O_CLASE: { Clase *c = (Clase *)obj; free(c->nombres_met); free(c->metodos); break; }
             case O_ANFITRION: { Anfitrion *a = (Anfitrion *)obj; /* nombre es propiedad del registro */ break; }
             case O_TAREA: { Tarea *t = (Tarea *)obj; if (t->tiene_resultado) marcar(t->resultado); break; }
             case O_CANAL: { Canal *c = (Canal *)obj; for (uint32_t i = 0; i < c->count; i++) marcar(c->buffer[(c->frente + i) % c->capacidad]); break; }
            default: break;
            }
            free(obj);
            obj = siguiente;
        }
        }
        v->objetos = NULL;
        v->objetos_viejos = NULL;
    }
    free(v->cadenas);
    v->cadenas = NULL;
    v->n_cadenas = 0;
    for (uint32_t i = 0; i < v->total_funciones; i++) {
        Funcion *f = &v->funciones[i];
        free(f->flags_celda);
        free(f->upvalues);
        free(f->const_i);
        free(f->const_d);
        free(f->const_s);
        free(f->codigo);
        free(f->lineas);
    }
    free(v->funciones);
    v->funciones = NULL;
    v->total_funciones = 0;
    for (uint32_t i = 0; i < v->n_modulos; i++) {
        free(v->modulos[i].exp_nombres);
        free(v->modulos[i].exp_gidx);
        free(v->modulos[i].fuente);
    }
    free(v->modulos);
    v->modulos = NULL;
    v->n_modulos = 0;
    free(v->fuente);
    v->fuente = NULL;
    v->largo_fuente = 0;

    v->n_globales = 0;
    v->n_manejadores = 0;
    v->n_niveles = 0;
    v->n_args_programa = 0;
    v->args_programa = NULL;
    v->manejadores_valor = NULL;
    v->error[0] = '\0';
    v->linea_error = 0;
    v->error_activo = 0;
    v->ultimo_status = JP_OK;
    v->sp = v->pila;
    v->marco = v->marcos - 1;
    v->pc_inicio = 0;
    v->piso_marco = v->marcos - 1;
    v->ultimo_valor = de_nulo();
    for (uint32_t i = 0; i < v->n_anfitriones; i++) free(v->anfitriones[i].nombre);
    free(v->anfitriones);
    v->anfitriones = NULL;
    v->n_anfitriones = 0;
    v->capacidad_anfitriones = 0;
    for (uint32_t i = 0; i < v->n_callbacks; i++) {
        if (v->callbacks[i].activo && v->callbacks[i].finalizador) {
            v->callbacks[i].finalizador(v->callbacks[i].userdata);
        }
        free(v->callbacks[i].nombre_jp);
    }
    free(v->callbacks);
    v->callbacks = NULL;
    v->n_callbacks = 0;
    v->capacidad_callbacks = 0;
    v->bytes_reservados = 0;
    v->umbral_gc = 8u * 1024u * 1024u;
    v->bytes_jovenes = 0;
    v->umbral_joven = 1024u * 1024u;
    v->objetos_viejos = NULL;
    v->n_recordados = 0;
    vm = NULL;
    free(v->globales);
    v->globales = NULL;
    free(v);
}

static void jp_liberar_objetos(JP_VM *v) {
    for (int pasada = 0; pasada < 2; pasada++) {
    Obj *obj = pasada == 0 ? v->objetos : v->objetos_viejos;
    while (obj) {
        Obj *siguiente = obj->siguiente;
        switch (obj->tipo) {
        case O_TEXTO: { Texto *t = (Texto *)obj; free(t->datos); break; }
        case O_LISTA: { Lista *l = (Lista *)obj; free(l->elementos); break; }
        case O_DICTO: { Dicto *d = (Dicto *)obj; free(d->entradas); free(d->indice); break; }
        case O_FUNCION: { Cierre *c = (Cierre *)obj; free(c->upvalues); break; }
        case O_CLASE: { Clase *c = (Clase *)obj; free(c->nombres_met); free(c->metodos); break; }
        case O_ANFITRION: { Anfitrion *a = (Anfitrion *)obj; free(a->nombre); break; }
        default: break;
        }
        free(obj);
        obj = siguiente;
    }
    }
    v->objetos = NULL;
    v->objetos_viejos = NULL;
}

static void jp_liberar_programa(JP_VM *v) {
    if (v->codigo_aot) {
        munmap(v->codigo_aot, v->largo_aot);
        v->codigo_aot = NULL;
        v->largo_aot = 0;
    }
    free(v->cadenas);
    v->cadenas = NULL;
    v->n_cadenas = 0;
    for (uint32_t i = 0; i < v->total_funciones; i++) {
        Funcion *f = &v->funciones[i];
        f->nativo = NULL;
        free(f->upvalues);
        free(f->const_i);
        free(f->const_d);
        free(f->const_s);
        free(f->codigo);
        free(f->lineas);
    }
    free(v->funciones);
    v->funciones = NULL;
    v->total_funciones = 0;
    for (uint32_t i = 0; i < v->n_modulos; i++) {
        free(v->modulos[i].exp_nombres);
        free(v->modulos[i].exp_gidx);
        free(v->modulos[i].fuente);
    }
    free(v->modulos);
    v->modulos = NULL;
    v->n_modulos = 0;
    free(v->fuente);
    v->fuente = NULL;
    v->largo_fuente = 0;
}

static void jp_limpiar_vm(JP_VM *v) {
    llamada_directo_limpiar();
    jp_liberar_programa(v);
    jp_liberar_objetos(v);
    v->n_globales = 0;
    v->n_manejadores = 0;
    v->n_niveles = 0;
    v->n_args_programa = 0;
    v->args_programa = NULL;
    v->manejadores_valor = NULL;
    v->error[0] = 0;
    v->linea_error = 0;
    v->error_activo = 0;
    v->ultimo_status = JP_OK;
    v->sp = v->pila;
    v->marco = v->marcos - 1;
    v->pc_inicio = 0;
    v->piso_marco = v->marcos - 1;
    v->ultimo_valor = de_nulo();
    v->bytes_reservados = 0;
    v->umbral_gc = 8u * 1024u * 1024u;
    v->bytes_jovenes = 0;
    v->umbral_joven = 1024u * 1024u;
    v->objetos_viejos = NULL;
    v->n_recordados = 0;
    /* Limpiar tablas de nativas para evitar use-after-free tras reset. */
    for (uint32_t i = 0; i < v->n_nativas_registradas; i++) {
        v->nativas_por_nombre[i] = NULL;
        v->nombres_nativas[i] = NULL;
    }
    v->n_nativas_registradas = 0;
}

JP_Status jp_vm_reset(JP_VM *v, JP_Error *error) {
    if (!v) return jp_error_ruta(NULL, error, JP_ERROR_ARGUMENT, "jp_vm_reset: VM inválida");
    if (v->manejadores_valor) return jp_error_ruta(v, error, JP_ERROR_STATE, "jp_vm_reset: hay valores vivos sobre la VM");
    if (jp_salto_cantidad >= (int)(sizeof(jp_salto_stack) / sizeof(jp_salto_stack[0]))) return jp_error_ruta(v, error, JP_ERROR_INTERNAL, "jp_vm_reset: recuperación de errores agotada");
    jmp_buf *salto = &jp_salto_stack[jp_salto_cantidad];
    int entrado = setjmp(*salto);
    jp_salto_cantidad += 1;
    JP_Status est = JP_ERROR_INTERNAL;
    if (entrado == 0) {
        jp_limpiar_vm(v);
        for (int i = 0; i < (int)v->n_bibliotecas_ffi; i++) {
            void *manejador = v->bibliotecas_ffi[i].manejador;
#if defined(_WIN32)
#else
            dlclose(manejador);
#endif
        }
        v->n_bibliotecas_ffi = 0;
        est = JP_OK;
    }
    jp_salto_cantidad -= 1;
    if (est != JP_OK) {
        return jp_error_ruta(v, error, v->ultimo_status, "%s", v->error);
    }
    return JP_OK;
}

JP_Status jp_vm_set_args(JP_VM *v, int32_t argc, const char *const *argv, JP_Error *error) {
    if (!v) return jp_error_ruta(NULL, error, JP_ERROR_ARGUMENT, "jp_vm_set_args: VM inválida");
    if (argc < 0) return jp_error_ruta(v, error, JP_ERROR_ARGUMENT, "jp_vm_set_args: cantidad negativa");
    char **copias = NULL;
    if (argc > 0) {
        copias = (char **)calloc((size_t)argc, sizeof(char *));
        if (!copias) return jp_error_ruta(v, error, JP_ERROR_MEMORY, "jp_vm_set_args: sin memoria");
        for (int32_t i = 0; i < argc; i++) {
            size_t n = strlen(argv[i]);
            copias[i] = (char *)malloc(n + 1);
            if (!copias[i]) { for (int32_t j = 0; j < i; j++) free(copias[j]); free(copias); return jp_error_ruta(v, error, JP_ERROR_MEMORY, "jp_vm_set_args: sin memoria"); }
            memcpy(copias[i], argv[i], n + 1);
        }
    }
    free(v->args_programa);
    v->args_programa = copias;
    v->n_args_programa = argc;
    return JP_OK;
}

JP_Status jp_compile(JP_VM *v, const char *source, size_t length, const char *filename,
                    JP_Buffer *out_buffer, JP_Error *error) {
    if (!source) return jp_error_ruta(v, error, JP_ERROR_ARGUMENT, "jp_compile: fuente nula");
    if (length == 0 && source[0]) length = strlen(source);
    if (!utf8_valido(source, length)) return jp_error_ruta(v, error, JP_ERROR_PARSE, "jp_compile: el código JP debe ser UTF-8 válido");
    char error_local[512];
    JpBlob blob = {0};
    if (!jp_compilar(source, length, filename ? filename : "<api>", &blob, error_local, sizeof(error_local))) {
        return jp_error_ruta(v, error, JP_ERROR_PARSE, "jp_compile: %s", error_local);
    }
    if (!out_buffer) { jp_blob_liberar(&blob); return jp_error_ruta(v, error, JP_ERROR_ARGUMENT, "jp_compile: se esperaba un buffer de salida"); }
    out_buffer->data = blob.datos;
    out_buffer->length = blob.largo;
    return JP_OK;
}

void jp_buffer_free(JP_Buffer *buffer) {
    if (!buffer) return;
    free(buffer->data);
    buffer->data = NULL;
    buffer->length = 0;
}

static JP_Status jp_ejecutar_blob(JP_VM *v, JpBlob *blob) {
    vm = v;
    if (blob->datos) preparar_programa(blob->datos, blob->largo);
    else { v->error[0] = '\0'; v->error_activo = 1; v->ultimo_status = JP_ERROR_STATE; return JP_ERROR_STATE; }
    instalar_nativas_estandar(v);
    /* las funciones anfitrionas registradas sobreviven a la carga de un
     * programa nuevo: se vuelven a definir en las globales del nuevo programa */
    for (uint32_t i = 0; i < v->n_anfitriones; i++) {
        if (!v->anfitriones[i].activo) continue;
        Anfitrion anfitrion_local;
        anfitrion_local.nombre = v->anfitriones[i].nombre;
        anfitrion_local.funcion = v->anfitriones[i].funcion;
        anfitrion_local.contexto = v->anfitriones[i].contexto;
        anfitrion_local.finalizador = v->anfitriones[i].finalizador;
        anfitrion_local.activo = 1;
        instalar_anfitrion(&anfitrion_local);
    }
    v->sp = v->pila;
    v->marco = v->marcos - 1;
    v->pc_inicio = 0;
    v->piso_marco = v->marcos - 1;
    v->n_manejadores = 0;
    v->n_niveles = 0;
    v->ultimo_valor = de_nulo();
    v->bytes_reservados = 0;
    v->umbral_gc = 8u * 1024u * 1024u;
    v->bytes_jovenes = 0;
    v->umbral_joven = 1024u * 1024u;
    v->objetos_viejos = NULL;
    v->n_recordados = 0;
    v->error[0] = '\0';
    v->linea_error = 0;
    v->error_activo = 0;
    ejecutar(&v->funciones[0]);
    if (v->error_activo) return v->ultimo_status;
    return JP_OK;
}

JP_Status jp_run_bytecode(JP_VM *v, const void *bytecode, size_t length, JP_Value **out_value, JP_Error *error) {
    if (out_value) *out_value = NULL;
    if (!v) return jp_error_ruta(NULL, error, JP_ERROR_ARGUMENT, "jp_run_bytecode: VM inválida");
    if (length < 24) return jp_error_ruta(v, error, JP_ERROR_STATE, "jp_run_bytecode: el bytecode es demasiado corto");
    if (memcmp(bytecode, "JPB1", 4) != 0) return jp_error_ruta(v, error, JP_ERROR_STATE, "jp_run_bytecode: el archivo no es bytecode de JP (.jpb)");
    if (v->funciones != NULL) {
        JP_Status est_prev = jp_vm_reset(v, error);
        if (est_prev != JP_OK) return est_prev;
    }
    if (jp_salto_cantidad >= (int)(sizeof(jp_salto_stack) / sizeof(jp_salto_stack[0]))) return jp_error_ruta(v, error, JP_ERROR_INTERNAL, "jp_run_bytecode: recuperación de errores agotada");
    jmp_buf *salto = &jp_salto_stack[jp_salto_cantidad];
    int entrado = setjmp(*salto);
    jp_salto_cantidad += 1;
    JP_Status est = JP_ERROR_INTERNAL;
    if (entrado == 0) {
        JpBlob blob;
        blob.datos = (unsigned char *)bytecode;
        blob.largo = length;
        est = jp_ejecutar_blob(v, &blob);
        if (est == JP_OK && out_value) *out_value = handle_nuevo(v, v->ultimo_valor);
    }
    jp_salto_cantidad -= 1;
    if (est != JP_OK) {
        if (out_value) *out_value = NULL;
        return jp_error_ruta(v, error, v->ultimo_status, "%s", v->error);
    }
    return JP_OK;
}

JP_Status jp_eval(JP_VM *v, const char *source, size_t length, JP_Value **out_value, JP_Error *error) {
    if (out_value) *out_value = NULL;
    if (v) vm = v;
    if (!v) return jp_error_ruta(NULL, error, JP_ERROR_ARGUMENT, "jp_eval: VM inválida");
    if (v->funciones != NULL) {
        JP_Status est_prev = jp_vm_reset(v, error);
        if (est_prev != JP_OK) return est_prev;
    }
    if (jp_salto_cantidad >= (int)(sizeof(jp_salto_stack) / sizeof(jp_salto_stack[0]))) return jp_error_ruta(v, error, JP_ERROR_INTERNAL, "jp_eval: recuperación de errores agotada");
    jmp_buf *salto = &jp_salto_stack[jp_salto_cantidad];
    volatile JpBlob blob = {0};
    int entrado = setjmp(*salto);
    jp_salto_cantidad += 1;
    JP_Status est = JP_ERROR_INTERNAL;
    if (entrado != 0) {
        jp_blob_liberar((JpBlob *)&blob);
        est = v->ultimo_status;
    }
    if (entrado == 0) {
        if (!source) {
            est = JP_ERROR_ARGUMENT;
            snprintf(v->error, sizeof(v->error), "jp_eval: fuente nula");
            v->linea_error = 0;
            v->error_activo = 1;
            v->ultimo_status = JP_ERROR_ARGUMENT;
        } else {
            if (length == 0) length = strlen(source);
            if (!utf8_valido(source, length)) {
                est = JP_ERROR_PARSE;
                snprintf(v->error, sizeof(v->error), "jp_eval: el código JP debe ser UTF-8 válido");
                v->linea_error = 0;
                v->error_activo = 1;
                v->ultimo_status = JP_ERROR_PARSE;
            } else {
                char error_local[512];
                if (!jp_compilar(source, length, "<api>", (JpBlob *)&blob, error_local, sizeof(error_local))) {
                    est = JP_ERROR_PARSE;
                    snprintf(v->error, sizeof(v->error), "jp_eval: %s", error_local);
                    v->linea_error = 0;
                    v->error_activo = 1;
                    v->ultimo_status = JP_ERROR_PARSE;
                } else {
                    est = jp_ejecutar_blob(v, (JpBlob *)&blob);
                    jp_blob_liberar((JpBlob *)&blob);
                }
            }
        }
        if (est == JP_OK && out_value) *out_value = handle_nuevo(v, v->ultimo_valor);
    }
    jp_salto_cantidad -= 1;
    if (est != JP_OK) {
        if (out_value) *out_value = NULL;
        return jp_error_ruta(v, error, v->ultimo_status, "%s", v->error);
    }
    return JP_OK;
}

JP_Status jp_load_file(JP_VM *v, const char *path, JP_Value **out_value, JP_Error *error) {
    if (out_value) *out_value = NULL;
    if (!v) return jp_error_ruta(NULL, error, JP_ERROR_ARGUMENT, "jp_load_file: VM inválida");
    if (!path) return jp_error_ruta(v, error, JP_ERROR_ARGUMENT, "jp_load_file: ruta nula");
    size_t n = strlen(path);
    if (n >= 4 && strcmp(path + n - 4, ".jpb") == 0) {
        FILE *f = fopen(path, "rb");
        if (!f) return jp_error_ruta(v, error, JP_ERROR_IO, "jp_load_file: no se pudo abrir '%s'", path);
        if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return jp_error_ruta(v, error, JP_ERROR_IO, "jp_load_file: no se pudo leer '%s'", path); }
        long tam = ftell(f);
        if (tam < 0) { fclose(f); return jp_error_ruta(v, error, JP_ERROR_IO, "jp_load_file: no se pudo leer '%s'", path); }
        rewind(f);
        unsigned char *datos = (unsigned char *)malloc((size_t)tam ? (size_t)tam : 1);
        size_t leidos = fread(datos, 1, (size_t)tam, f);
        fclose(f);
        if ((long)leidos != tam) { free(datos); return jp_error_ruta(v, error, JP_ERROR_IO, "jp_load_file: no se pudo leer '%s'", path); }
        JP_Status est = jp_run_bytecode(v, datos, (size_t)tam, out_value, error);
        free(datos);
        return est;
    }
    if (n >= 3 && strcmp(path + n - 3, ".jp") == 0) {
        FILE *f = fopen(path, "rb");
        if (!f) return jp_error_ruta(v, error, JP_ERROR_IO, "jp_load_file: no se pudo abrir '%s'", path);
        if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return jp_error_ruta(v, error, JP_ERROR_IO, "jp_load_file: no se pudo leer '%s'", path); }
        long tam = ftell(f);
        if (tam < 0) { fclose(f); return jp_error_ruta(v, error, JP_ERROR_IO, "jp_load_file: no se pudo leer '%s'", path); }
        rewind(f);
        char *datos = (char *)malloc((size_t)tam ? (size_t)tam + 1 : 1);
        size_t leidos = fread(datos, 1, (size_t)tam, f);
        fclose(f);
        datos[leidos] = '\0';
        JP_Buffer buffer = {0};
        JP_Status ec = jp_compile(v, datos, (size_t)tam, path, &buffer, error);
        free(datos);
        if (ec != JP_OK) return ec;
        JP_Status est = jp_run_bytecode(v, buffer.data, buffer.length, out_value, error);
        jp_buffer_free(&buffer);
        return est;
    }
    return jp_error_ruta(v, error, JP_ERROR_IO, "jp_load_file: no se pudo cargar '%s'", path);
}

JP_Status jp_call(JP_VM *v, const char *name, JP_Value *const *args, uint64_t argc, JP_Value **out_value, JP_Error *error) {
    if (out_value) *out_value = NULL;
    if (v) vm = v;
    if (!v) return jp_error_ruta(NULL, error, JP_ERROR_ARGUMENT, "jp_call: VM inválida");
    if (!name) return jp_error_ruta(v, error, JP_ERROR_ARGUMENT, "jp_call: nombre de función nulo");
    if (v->total_funciones == 0) return jp_error_ruta(v, error, JP_ERROR_STATE, "jp_call: la VM no tiene programa cargado");
    if (argc > 255u) return jp_error_ruta(v, error, JP_ERROR_ARGUMENT, "jp_call: demasiados argumentos");
    if (jp_salto_cantidad >= (int)(sizeof(jp_salto_stack) / sizeof(jp_salto_stack[0]))) return jp_error_ruta(v, error, JP_ERROR_INTERNAL, "jp_call: recuperación de errores agotada");
    jmp_buf *salto = &jp_salto_stack[jp_salto_cantidad];
    volatile Valor *valores_vol = NULL;
    int entrado = setjmp(*salto);
    jp_salto_cantidad += 1;
    JP_Status est = JP_ERROR_INTERNAL;
    if (entrado != 0) {
        free((void *)valores_vol);
        est = v->ultimo_status;
    }
    if (entrado == 0) {
        Funcion *f = NULL;
        for (uint32_t i = 0; i < v->total_funciones; i++) {
            if (!strcmp(v->funciones[i].nombre->datos, name)) { f = &v->funciones[i]; break; }
        }
        if (!f) {
            est = JP_ERROR_RUNTIME;
            snprintf(v->error, sizeof(v->error), "jp_call: no existe la función '%s'", name);
            v->linea_error = 0;
            v->error_activo = 1;
            v->ultimo_status = JP_ERROR_RUNTIME;
        } else {
            valores_vol = (Valor *)malloc(sizeof(Valor) * ((size_t)argc + 1));
            Valor *valores = (Valor *)valores_vol;
            int hubo_error = 0;
            for (uint64_t i = 0; i < argc; i++) {
                if (args[i]->vm != v) { hubo_error = 1; break; }
                valores[i] = args[i]->valor;
            }
            Valor resultado = de_nulo();
            if (hubo_error) {
                est = JP_ERROR_STATE;
                snprintf(v->error, sizeof(v->error), "jp_call: el argumento %llu pertenece a otra VM", (unsigned long long)argc);
            } else {
                Cierre *cierre = (Cierre *)nuevo_objeto(sizeof(Cierre), O_FUNCION);
                cierre->funcion = f;
                cierre->n_upvalues = 0;
                cierre->upvalues = (Obj **)memoria(sizeof(Obj *));
                resultado = llamar_valor(de_objeto((Obj *)cierre), (int)argc, valores);
                if (v->error_activo) est = v->ultimo_status;
                else est = JP_OK;
                free(valores);
                valores_vol = NULL;
            }
            if (est == JP_OK) *out_value = handle_nuevo(v, resultado);
        }
    }
    jp_salto_cantidad -= 1;
    if (est != JP_OK) { if (out_value) *out_value = NULL; return jp_error_ruta(v, error, v->ultimo_status, "%s", v->error); }
    return JP_OK;
}

JP_Status jp_global_get(JP_VM *v, const char *name, JP_Value **out_value, JP_Error *error) {
    if (out_value) *out_value = NULL;
    if (!v) return jp_error_ruta(NULL, error, JP_ERROR_ARGUMENT, "jp_global_get: VM inválida");
    if (!name) return jp_error_ruta(v, error, JP_ERROR_ARGUMENT, "jp_global_get: nombre nulo");
    if (v->total_funciones == 0) return jp_error_ruta(v, error, JP_ERROR_STATE, "jp_global_get: la VM no tiene programa cargado");
    for (uint32_t i = 0; i < v->n_globales; i++) {
        Global *g = &v->globales[i];
        if (g->definido && g->nombre && !strcmp(g->nombre->datos, name)) {
            if (out_value) *out_value = handle_nuevo(v, g->valor);
            return JP_OK;
        }
    }
    return jp_error_ruta(v, error, JP_ERROR_RUNTIME, "jp_global_get: la global '%s' no existe", name);
}

JP_Status jp_global_set(JP_VM *v, const char *name, const JP_Value *value, JP_Error *error) {
    if (!v) return jp_error_ruta(NULL, error, JP_ERROR_ARGUMENT, "jp_global_set: VM inválida");
    if (!name) return jp_error_ruta(v, error, JP_ERROR_ARGUMENT, "jp_global_set: nombre nulo");
    if (!value || value->vm != v) return jp_error_ruta(v, error, JP_ERROR_STATE, "jp_global_set: el valor no pertenece a la VM");
    if (v->total_funciones == 0) return jp_error_ruta(v, error, JP_ERROR_STATE, "jp_global_set: la VM no tiene programa cargado");
    for (uint32_t i = 0; i < v->n_globales; i++) {
        Global *g = &v->globales[i];
        if (g->definido && g->nombre && !strcmp(g->nombre->datos, name)) {
            g->valor = value->valor;
            return JP_OK;
        }
    }
    if (v->n_globales < GLOBALES_MAX) {
        Global *g = &v->globales[v->n_globales++];
        g->nombre = nuevo_texto(name);
        g->valor = value->valor;
        g->definido = 1;
    }
    return JP_OK;
}

int jp_function_exists(JP_VM *v, const char *name) {
    if (!v || !name) return 0;
    if (v->total_funciones == 0) return 0;
    for (uint32_t i = 0; i < v->total_funciones; i++) {
        if (!strcmp(v->funciones[i].nombre->datos, name)) return 1;
    }
    return 0;
}

int jp_global_exists(JP_VM *v, const char *name) {
    if (!v || !name) return 0;
    if (v->n_funciones == 0) return 0;
    for (uint32_t i = 0; i < v->n_globales; i++) {
        Global *g = &v->globales[i];
        if (g->definido && g->nombre && !strcmp(g->nombre->datos, name)) return 1;
    }
    return 0;
}

JP_Status jp_value_new_null(JP_VM *v, JP_Value **out_value) {
    if (!v || !out_value) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_new_null: datos inválidos");
    *out_value = handle_nuevo(v, de_nulo());
    return JP_OK;
}

JP_Status jp_value_new_bool(JP_VM *v, int32_t value, JP_Value **out_value) {
    if (!v || !out_value) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_new_bool: datos inválidos");
    *out_value = handle_nuevo(v, de_bool(value != 0));
    return JP_OK;
}

JP_Status jp_value_new_int(JP_VM *v, int64_t value, JP_Value **out_value) {
    if (!v || !out_value) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_new_int: datos inválidos");
    *out_value = handle_nuevo(v, de_entero(value));
    return JP_OK;
}

JP_Status jp_value_new_double(JP_VM *v, double value, JP_Value **out_value) {
    if (!v || !out_value) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_new_double: datos inválidos");
    *out_value = handle_nuevo(v, de_decimal(value));
    return JP_OK;
}

JP_Status jp_value_new_text(JP_VM *v, const char *utf8, size_t length, JP_Value **out_value) {
    if (!v || !out_value || !utf8) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_new_text: datos inválidos");
    if (!utf8_valido(utf8, length)) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_new_text: el texto debe ser UTF-8 válido");
    *out_value = handle_nuevo(v, de_texto(nuevo_texto_largo(utf8, (uint32_t)length)));
    return JP_OK;
}

JP_Status jp_value_new_list(JP_VM *v, uint64_t capacity, JP_Value **out_value) {
    if (!v || !out_value) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_new_list: datos inválidos");
    *out_value = handle_nuevo(v, de_lista(nueva_lista((uint32_t)(capacity ? capacity : 0))));
    return JP_OK;
}

JP_Status jp_value_new_dict(JP_VM *v, JP_Value **out_value) {
    if (!v || !out_value) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_new_dict: datos inválidos");
    *out_value = handle_nuevo(v, de_objeto((Obj *)nuevo_dicto()));
    return JP_OK;
}

JP_ValueType jp_value_type(JP_VM *v, const JP_Value *value) {
    if (!v || !value || value->vm != v) return JP_VALUE_OTHER;
    switch (value->valor.etiqueta) {
    case T_NULO: return JP_VALUE_NULL;
    case T_BOOL: return JP_VALUE_BOOL;
    case T_INT: return JP_VALUE_INT;
    case T_DBL: return JP_VALUE_DOUBLE;
    case T_OBJ:
        switch (value->valor.v.obj->tipo) {
        case O_TEXTO: return JP_VALUE_TEXT;
        case O_LISTA: return JP_VALUE_LIST;
        case O_DICTO: return JP_VALUE_DICT;
        case O_FUNCION: return JP_VALUE_FUNCTION;
        case O_PUNTERO: return JP_VALUE_POINTER;
        default: return JP_VALUE_OTHER;
        }
    default: return JP_VALUE_OTHER;
    }
}

JP_Status jp_value_as_bool(JP_VM *v, const JP_Value *value, int32_t *out) {
    if (!v || !value || !out) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_as_bool: datos inválidos");
    if (value->vm != v) return jp_error_ruta(v, NULL, JP_ERROR_STATE, "jp_value_as_bool: el valor pertenece a otra VM");
    if (value->valor.etiqueta != T_BOOL) return jp_error_ruta(v, NULL, JP_ERROR_TYPE, "jp_value_as_bool: se esperaba un booleano");
    *out = value->valor.v.entero != 0;
    return JP_OK;
}

JP_Status jp_value_as_int(JP_VM *v, const JP_Value *value, int64_t *out) {
    if (!v || !value || !out) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_as_int: datos inválidos");
    if (value->vm != v) return jp_error_ruta(v, NULL, JP_ERROR_STATE, "jp_value_as_int: el valor pertenece a otra VM");
    if (value->valor.etiqueta != T_INT) return jp_error_ruta(v, NULL, JP_ERROR_TYPE, "jp_value_as_int: se esperaba un entero de 64 bits");
    *out = value->valor.v.entero;
    return JP_OK;
}

JP_Status jp_value_as_double(JP_VM *v, const JP_Value *value, double *out) {
    if (!v || !value || !out) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_as_double: datos inválidos");
    if (value->vm != v) return jp_error_ruta(v, NULL, JP_ERROR_STATE, "jp_value_as_double: el valor pertenece a otra VM");
    if (value->valor.etiqueta != T_INT && value->valor.etiqueta != T_DBL) return jp_error_ruta(v, NULL, JP_ERROR_TYPE, "jp_value_as_double: se esperaba un número");
    *out = value->valor.etiqueta == T_INT ? (double)value->valor.v.entero : value->valor.v.decimal;
    return JP_OK;
}

JP_Status jp_value_as_text(JP_VM *v, const JP_Value *value, const char **utf8, size_t *length) {
    if (!v || !value || !utf8 || !length) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_as_text: datos inválidos");
    if (value->vm != v) return jp_error_ruta(v, NULL, JP_ERROR_STATE, "jp_value_as_text: el valor pertenece a otra VM");
    if (value->valor.etiqueta != T_OBJ || value->valor.v.obj->tipo != O_TEXTO) return jp_error_ruta(v, NULL, JP_ERROR_TYPE, "jp_value_as_text: se esperaba texto");
    *utf8 = ((Texto *)value->valor.v.obj)->datos;
    *length = ((Texto *)value->valor.v.obj)->largo;
    return JP_OK;
}

JP_Status jp_value_list_length(JP_VM *v, const JP_Value *value, uint64_t *out) {
    if (!v || !value || !out) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_list_length: datos inválidos");
    if (value->vm != v) return jp_error_ruta(v, NULL, JP_ERROR_STATE, "jp_value_list_length: el valor pertenece a otra VM");
    if (value->valor.etiqueta != T_OBJ || value->valor.v.obj->tipo != O_LISTA) return jp_error_ruta(v, NULL, JP_ERROR_TYPE, "jp_value_list_length: se esperaba lista");
    *out = ((Lista *)value->valor.v.obj)->largo;
    return JP_OK;
}

JP_Status jp_value_list_get(JP_VM *v, const JP_Value *value, uint64_t index, JP_Value **out_value) {
    if (!v || !value || !out_value) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_list_get: datos inválidos");
    if (value->vm != v) return jp_error_ruta(v, NULL, JP_ERROR_STATE, "jp_value_list_get: el valor pertenece a otra VM");
    if (value->valor.etiqueta != T_OBJ || value->valor.v.obj->tipo != O_LISTA) return jp_error_ruta(v, NULL, JP_ERROR_TYPE, "jp_value_list_get: se esperaba lista");
    Lista *l = (Lista *)value->valor.v.obj;
    if (index >= l->largo) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_list_get: índice fuera de rango");
    if (out_value) *out_value = handle_nuevo(v, l->elementos[index]);
    return JP_OK;
}

JP_Status jp_value_list_set(JP_VM *v, JP_Value *value, uint64_t index, const JP_Value *nuevo) {
    if (!v || !value || !nuevo) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_list_set: datos inválidos");
    if (value->vm != v || nuevo->vm != v) return jp_error_ruta(v, NULL, JP_ERROR_STATE, "jp_value_list_set: la lista o el valor pertenecen a otra VM");
    if (value->valor.etiqueta != T_OBJ || value->valor.v.obj->tipo != O_LISTA) return jp_error_ruta(v, NULL, JP_ERROR_TYPE, "jp_value_list_set: se esperaba lista");
    Lista *l = (Lista *)value->valor.v.obj;
    if (index >= l->largo) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_list_set: índice fuera de rango");
    barrera_escritura((Obj *)l);
    l->elementos[index] = nuevo->valor;
    return JP_OK;
}

JP_Status jp_value_list_push(JP_VM *v, JP_Value *value, const JP_Value *nuevo) {
    if (!v || !value || !nuevo) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_list_push: datos inválidos");
    if (value->vm != v || nuevo->vm != v) return jp_error_ruta(v, NULL, JP_ERROR_STATE, "jp_value_list_push: la lista o el valor pertenecen a otra VM");
    if (value->valor.etiqueta != T_OBJ || value->valor.v.obj->tipo != O_LISTA) return jp_error_ruta(v, NULL, JP_ERROR_TYPE, "jp_value_list_push: se esperaba lista");
    Lista *l = (Lista *)value->valor.v.obj;
    if (l->largo >= l->capacidad) lista_asegurar(l, l->largo + 1);
    lista_agregar(l, nuevo->valor);
    return JP_OK;
}

JP_Status jp_value_dict_length(JP_VM *v, const JP_Value *value, uint64_t *out) {
    if (!v || !value || !out) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_dict_length: datos inválidos");
    if (value->vm != v) return jp_error_ruta(v, NULL, JP_ERROR_STATE, "jp_value_dict_length: el valor pertenece a otra VM");
    if (value->valor.etiqueta != T_OBJ || value->valor.v.obj->tipo != O_DICTO) return jp_error_ruta(v, NULL, JP_ERROR_TYPE, "jp_value_dict_length: se esperaba diccionario");
    *out = ((Dicto *)value->valor.v.obj)->largo;
    return JP_OK;
}

JP_Status jp_value_dict_get(JP_VM *v, const JP_Value *value, const char *key, JP_Value **out_value) {
    if (!v || !value || !key || !out_value) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_dict_get: datos inválidos");
    if (value->vm != v) return jp_error_ruta(v, NULL, JP_ERROR_STATE, "jp_value_dict_get: el valor pertenece a otra VM");
    if (value->valor.etiqueta != T_OBJ || value->valor.v.obj->tipo != O_DICTO) return jp_error_ruta(v, NULL, JP_ERROR_TYPE, "jp_value_dict_get: se esperaba diccionario");
    Dicto *d = (Dicto *)value->valor.v.obj;
    Texto *clave = nuevo_texto(key);
    uint32_t ranura = dicto_ranura(d, clave);
    if (d->indice[ranura] == 0) return jp_error_ruta(v, NULL, JP_ERROR_RUNTIME, "jp_value_dict_get: la clave '%s' no existe", key);
    uint32_t entry_idx = d->indice[ranura] - 1;
    if (out_value) *out_value = handle_nuevo(v, d->entradas[entry_idx].valor);
    return JP_OK;
}

JP_Status jp_value_dict_set(JP_VM *v, JP_Value *value, const char *key, const JP_Value *nuevo) {
    if (!v || !value || !key || !nuevo) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_dict_set: datos inválidos");
    if (value->vm != v || nuevo->vm != v) return jp_error_ruta(v, NULL, JP_ERROR_STATE, "jp_value_dict_set: la lista o el valor pertenecen a otra VM");
    if (value->valor.etiqueta != T_OBJ || value->valor.v.obj->tipo != O_DICTO) return jp_error_ruta(v, NULL, JP_ERROR_TYPE, "jp_value_dict_set: se esperaba diccionario");
    Dicto *d = (Dicto *)value->valor.v.obj;
    Texto *clave = nuevo_texto(key);
    dicto_poner(d, clave, nuevo->valor);
    return JP_OK;
}

JP_Status jp_value_dict_keys(JP_VM *v, const JP_Value *value, JP_Value **out_list) {
    if (!v || !value || !out_list) return jp_error_ruta(v, NULL, JP_ERROR_ARGUMENT, "jp_value_dict_keys: datos inválidos");
    if (value->vm != v) return jp_error_ruta(v, NULL, JP_ERROR_STATE, "jp_value_dict_keys: el valor pertenece a otra VM");
    if (value->valor.etiqueta != T_OBJ || value->valor.v.obj->tipo != O_DICTO) return jp_error_ruta(v, NULL, JP_ERROR_TYPE, "jp_value_dict_keys: se esperaba diccionario");
    Dicto *d = (Dicto *)value->valor.v.obj;
    Lista *l = nueva_lista(d->largo);
    for (uint32_t i = 0; i < d->largo; i++) lista_agregar(l, de_texto(d->entradas[i].clave));
    *out_list = handle_nuevo(v, de_lista(l));
    return JP_OK;
}

void jp_value_release(JP_VM *v, JP_Value *value) {
    if (!v || !value) return;
    if (value->vm != v) return;
    handle_liberar(v, value);
}

JP_Status jp_register_host_function(JP_VM *v, const char *name, JP_HostFunction function, void *contexto, void (*finalizador)(void *), JP_Error *error) {
    if (v) vm = v;
    if (!v) return jp_error_ruta(NULL, error, JP_ERROR_ARGUMENT, "jp_register_host_function: VM inválida");
    if (!name || !function) return jp_error_ruta(v, error, JP_ERROR_ARGUMENT, "jp_register_host_function: datos inválidos");
    for (uint32_t i = 0; i < v->n_anfitriones; i++) {
        if (!strcmp(v->anfitriones[i].nombre, name)) {
            v->anfitriones[i].funcion = function;
            v->anfitriones[i].contexto = contexto;
            v->anfitriones[i].finalizador = finalizador;
            for (uint32_t g = 0; g < v->n_globales; g++) {
                Global *gr = &v->globales[g];
                if (gr->definido && gr->nombre && !strcmp(gr->nombre->datos, name)) {
                    Obj *objeto = gr->valor.v.obj;
                    if (objeto && objeto->tipo == O_ANFITRION) ((Anfitrion *)objeto)->activo = 1;
                    gr->valor = de_objeto(objeto);
                }
            }
            return JP_OK;
        }
    }
    if (v->n_anfitriones >= v->capacidad_anfitriones) {
        uint32_t nueva = v->capacidad_anfitriones ? v->capacidad_anfitriones * 2 : 8;
        RegistroAnfitrion *datos = (RegistroAnfitrion *)realloc(v->anfitriones, sizeof(RegistroAnfitrion) * nueva);
        if (!datos) return jp_error_ruta(v, error, JP_ERROR_MEMORY, "jp_register_host_function: sin memoria");
        v->anfitriones = datos;
        v->capacidad_anfitriones = nueva;
    }
    RegistroAnfitrion *r = &v->anfitriones[v->n_anfitriones++];
    r->nombre = (char *)malloc(strlen(name) + 1);
    if (!r->nombre) return jp_error_ruta(v, error, JP_ERROR_MEMORY, "jp_register_host_function: sin memoria");
    strcpy(r->nombre, name);
    r->funcion = function;
    r->contexto = contexto;
    r->finalizador = finalizador;
    Anfitrion temporal;
    temporal.nombre = r->nombre;
    temporal.funcion = function;
    temporal.contexto = contexto;
    temporal.finalizador = finalizador;
    temporal.activo = 1;
    instalar_anfitrion(&temporal);
    return JP_OK;
}

JP_Status jp_unregister_host_function(JP_VM *v, const char *name, JP_Error *error) {
    if (!v) return jp_error_ruta(NULL, error, JP_ERROR_ARGUMENT, "jp_unregister_host_function: VM inválida");
    if (!name) return jp_error_ruta(v, error, JP_ERROR_ARGUMENT, "jp_unregister_host_function: nombre nulo");
    for (uint32_t i = 0; i < v->n_anfitriones; i++) {
        if (!strcmp(v->anfitriones[i].nombre, name)) {
            v->anfitriones[i].activo = 0;
            for (uint32_t g = 0; g < v->n_globales; g++) {
                Global *gr = &v->globales[g];
                if (gr->definido && gr->nombre && !strcmp(gr->nombre->datos, name)) {
                    gr->valor = de_nulo();
                    gr->definido = 0;
                }
            }
            return JP_OK;
        }
    }
    return jp_error_ruta(v, error, JP_ERROR_RUNTIME, "jp_unregister_host_function: la función '%s' no está registrada", name);
}

void jp_error_set(JP_VM *v, JP_Status status, const char *message) {
    if (!v) return;
    vm = v;
    if (message) snprintf(v->error, sizeof(v->error), "%s", message);
    v->linea_error = 0;
    v->error_activo = 1;
    v->ultimo_status = status;
}

/* ============================================================
 * C → JP Callbacks
 * ============================================================ */

static void callback_finalizar_registro(RegistroCallback *r) {
    if (r->finalizador) r->finalizador(r->userdata);
    free(r->nombre_jp);
    r->nombre_jp = NULL;
    r->callback = NULL;
    r->userdata = NULL;
    r->finalizador = NULL;
    r->activo = 0;
}

JP_Status jp_callback_create(JP_VM *v, const char *function_name,
                             JP_CallbackFunction callback,
                             void *userdata,
                             void (*finalizer)(void *),
                             JP_Callback **out_callback,
                             JP_Error *error) {
    if (v) vm = v;
    if (!v) return jp_error_ruta(NULL, error, JP_ERROR_ARGUMENT, "jp_callback_create: VM inválida");
    if (!function_name || !callback || !out_callback) {
        return jp_error_ruta(v, error, JP_ERROR_ARGUMENT, "jp_callback_create: argumentos inválidos");
    }
    *out_callback = NULL;

    /* Verificar que la función JP existe */
    if (!jp_function_exists(v, function_name)) {
        return jp_error_ruta(v, error, JP_ERROR_RUNTIME,
                             "jp_callback_create: la función JP '%s' no existe", function_name);
    }

    if (v->n_callbacks >= v->capacidad_callbacks) {
        uint32_t nueva = v->capacidad_callbacks ? v->capacidad_callbacks * 2 : 8;
        RegistroCallback *datos = (RegistroCallback *)realloc(v->callbacks, sizeof(RegistroCallback) * nueva);
        if (!datos) return jp_error_ruta(v, error, JP_ERROR_MEMORY, "jp_callback_create: sin memoria");
        v->callbacks = datos;
        v->capacidad_callbacks = nueva;
    }

    RegistroCallback *r = &v->callbacks[v->n_callbacks++];
    r->nombre_jp = (char *)malloc(strlen(function_name) + 1);
    if (!r->nombre_jp) return jp_error_ruta(v, error, JP_ERROR_MEMORY, "jp_callback_create: sin memoria");
    strcpy(r->nombre_jp, function_name);
    r->callback = callback;
    r->userdata = userdata;
    r->finalizador = finalizer;
    r->activo = 1;

    /* Crear objeto CallbackJP para que el GC lo rastree */
    CallbackJP *cb = (CallbackJP *)nuevo_objeto(sizeof(CallbackJP), O_ANFITRION);
    cb->nombre_jp = r->nombre_jp;
    cb->callback = callback;
    cb->userdata = userdata;
    cb->finalizador = finalizer;
    cb->vm = v;
    cb->activo = 1;

    *out_callback = (JP_Callback *)cb;
    return JP_OK;
}

JP_Status jp_callback_invoke(JP_Callback *callback, int32_t argc,
                             JP_Value *const *argv,
                             JP_Value **result,
                             JP_Error *error) {
    CallbackJP *cb = (CallbackJP *)callback;
    if (!cb || !cb->activo) {
        return jp_error_ruta(NULL, error, JP_ERROR_STATE, "jp_callback_invoke: callback inválido o destruido");
    }
    if (!cb->vm) {
        return jp_error_ruta(NULL, error, JP_ERROR_STATE, "jp_callback_invoke: VM no asociada");
    }
    if (cb->vm != argv[0]->vm) {
        return jp_error_ruta(cb->vm, error, JP_ERROR_STATE, "jp_callback_invoke: callback pertenece a otra VM");
    }
    if (!cb->callback) {
        return jp_error_ruta(cb->vm, error, JP_ERROR_INTERNAL, "jp_callback_invoke: callback sin función");
    }

    /* Llamar al wrapper C que a su vez llama a la función JP */
    return cb->callback(cb->vm, argc, argv, result, cb->userdata);
}

void jp_callback_destroy(JP_Callback *callback) {
    if (!callback) return;
    CallbackJP *cb = (CallbackJP *)callback;
    if (!cb->activo) return;

    JP_VM *v = cb->vm;
    if (v) {
        /* Buscar y marcar inactivo en el registro */
        for (uint32_t i = 0; i < v->n_callbacks; i++) {
            if (v->callbacks[i].activo && !strcmp(v->callbacks[i].nombre_jp, cb->nombre_jp)) {
                callback_finalizar_registro(&v->callbacks[i]);
                break;
            }
        }
    }

    /* El finalizador ya se llamó en callback_finalizar_registro */
    cb->activo = 0;
    cb->vm = NULL;
    /* El objeto será liberado por el GC */
}

/* ============================================================
 * FFI avanzado (requiere libffi en tiempo de compilación)
 * ============================================================ */

JP_Status jp_ffi_register_callback(JP_VM *v, const char *name,
                                   const JP_FFIArg *arg_types, int32_t argc,
                                   JP_FFIType return_type,
                                   JP_FFICallback callback,
                                   void *userdata,
                                   void (*finalizer)(void *),
                                   JP_Error *error) {
    (void)v; (void)name; (void)arg_types; (void)argc; (void)return_type;
    (void)callback; (void)userdata; (void)finalizer;
    return jp_error_ruta(v, error, JP_ERROR_UNSUPPORTED,
                         "jp_ffi_register_callback: requiere libffi (compilar con -DHAVE_LIBFFI)");
}

JP_Status jp_ffi_unregister_callback(JP_VM *v, const char *name, JP_Error *error) {
    (void)v; (void)name;
    return jp_error_ruta(v, error, JP_ERROR_UNSUPPORTED,
                         "jp_ffi_unregister_callback: requiere libffi (compilar con -DHAVE_LIBFFI)");
}

JP_Status jp_ffi_call(JP_VM *v, const char *library, const char *symbol,
                      const JP_FFIArg *args, int32_t argc,
                      JP_FFIType return_type,
                      JP_FFIArg *result,
                      JP_Error *error) {
    (void)v; (void)library; (void)symbol; (void)args; (void)argc;
    (void)return_type; (void)result;
    return jp_error_ruta(v, error, JP_ERROR_UNSUPPORTED,
                         "jp_ffi_call: requiere libffi (compilar con -DHAVE_LIBFFI)");
}


/* ----------------------------------------------------- Concurrencia (tareas) */
/* Argumentos pasados a la tarea */
typedef struct {
    Tarea *tarea;
    int argc;
    Valor args[8];
} TareaArgs;

/* VM hija para un hilo: comparte el programa, las nativas y los módulos del
 * padre, copia sus globales (snapshot) y tiene el GC apagado. Así cada hilo
 * ejecuta con su propia pila de marcos y no se pisan. Deuda conocida: los
 * objetos que crea el hilo viven hasta que muere el proceso. */
static VM *vm_hija(VM *padre) {
    VM *guardado = vm;
    VM *hijo = NULL;
    if (jp_vm_create(&hijo, NULL) != JP_OK || !hijo) {
        vm = guardado;
        return NULL;
    }
    hijo->funciones = padre->funciones;
    hijo->n_funciones = padre->n_funciones;
    hijo->funciones_deblob = padre->funciones_deblob;
    hijo->total_funciones = padre->total_funciones;
    hijo->cadenas = padre->cadenas;
    hijo->n_cadenas = padre->n_cadenas;
    hijo->modulos = padre->modulos;
    hijo->n_modulos = padre->n_modulos;
    for (uint32_t i = 0; i < padre->n_nativas_registradas && i < NATIVAS_MAX; i++) {
        hijo->nativas_por_nombre[i] = padre->nativas_por_nombre[i];
        hijo->nombres_nativas[i] = padre->nombres_nativas[i];
    }
    hijo->n_nativas_registradas = padre->n_nativas_registradas;
    hijo->globales = padre->globales;   /* globales compartidos entre hilos */
    hijo->n_globales = padre->n_globales;
    hijo->args_programa = padre->args_programa;
    hijo->n_args_programa = padre->n_args_programa;
    hijo->umbral_gc = (size_t)-1;   /* sin GC en el hijo */
    vm = guardado;
    return hijo;
}

static void *tarea_hilo(void *arg) {
    TareaArgs *ta = (TareaArgs *)arg;
    Tarea *t = ta->tarea;
    JP_VM *v = t->vm;
    JP_VM *hijo = vm_hija(v);
    if (hijo) v = hijo;
    vm = v;
    pthread_mutex_lock(&vm_mutex);
    run_tomar();
    JP_Value **argv = NULL;
    if (ta->argc > 0) {
        argv = (JP_Value **)malloc(sizeof(JP_Value *) * ta->argc);
        for (int i = 0; i < ta->argc; i++) {
            JP_Value *h = handle_nuevo(v, ta->args[i]);
            argv[i] = h;
        }
    }
    JP_Value *resultado = NULL;
    JP_Error err;
    JP_Status st = jp_call(v, t->funcion->nombre->datos, (JP_Value *const *)argv, ta->argc, &resultado, &err);
    if (argv) free(argv);
    if (st == JP_OK && resultado) {
        barrera_escritura((Obj *)t);
        t->resultado = resultado->valor;
        t->tiene_resultado = 1;
    }
    t->terminada = 1;
    run_soltar();
    pthread_mutex_unlock(&vm_mutex);
    free(ta);
    return NULL;
}

static Valor nativa_iniciar_tarea(VM *v, int argc, Valor *args) {
    if (argc < 1 || args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_FUNCION)
        error_en(0, "iniciar_tarea(funcion, ...) espera una función");
    Cierre *cierre = (Cierre *)args[0].v.obj;
    Funcion *funcion = cierre->funcion;

    Tarea *t = (Tarea *)nuevo_objeto(sizeof(Tarea), O_TAREA);
    t->funcion = funcion;
    t->vm = v;
    t->terminada = 0;
    t->tiene_resultado = 0;
    t->resultado = de_nulo();

    TareaArgs *ta = (TareaArgs *)malloc(sizeof(TareaArgs));
    ta->tarea = t;
    ta->argc = argc - 1;
    if (ta->argc > 8) ta->argc = 8;
    for (int i = 0; i < ta->argc; i++) ta->args[i] = args[1 + i];

    pthread_create(&t->hilo, NULL, tarea_hilo, ta);
    return de_objeto((Obj *)t);
}

static Valor nativa_esperar_tarea(VM *v, int argc, Valor *args) {
    if (argc < 1 || args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TAREA)
        error_en(0, "esperar_tarea(tarea) espera una tarea");
    Tarea *t = (Tarea *)args[0].v.obj;
    run_soltar();   /* la tarea necesita el cerrojo para terminar */
    pthread_join(t->hilo, NULL);
    run_tomar();
    t->terminada = 1;
    if (t->tiene_resultado) return t->resultado;
    return de_nulo();
}

static Valor nativa_tarea_terminada(VM *v, int argc, Valor *args) {
    if (argc < 1 || args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TAREA)
        error_en(0, "tarea_terminada(tarea) espera una tarea");
    Tarea *t = (Tarea *)args[0].v.obj;
    return de_bool(t->terminada);
}


/* ----------------------------------------------------- Canales */
static Valor nativa_crear_canal(VM *v, int argc, Valor *args) {
    (void)argc; (void)args;
    uint32_t cap = 16;
    if (argc > 0 && args[0].etiqueta == T_INT) cap = (uint32_t)args[0].v.entero;
    if (cap < 1) cap = 1;
    Canal *c = (Canal *)nuevo_objeto(sizeof(Canal), O_CANAL);
    c->capacidad = cap;
    c->buffer = (Valor *)malloc(sizeof(Valor) * cap);
    c->frente = 0;
    c->fondo = 0;
    c->count = 0;
    c->cerrado = 0;
    c->vm = v;
    pthread_mutex_init(&c->mutex, NULL);
    pthread_cond_init(&c->cond, NULL);
    return de_objeto((Obj *)c);
}

static Valor nativa_enviar(VM *v, int argc, Valor *args) {
    if (argc < 2 || args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_CANAL)
        error_en(0, "enviar(canal, valor) espera canal, valor");
    run_soltar();   /* si el canal está lleno, dejar que otros corran */
    Canal *c = (Canal *)args[0].v.obj;
    pthread_mutex_lock(&c->mutex);
    while (c->count >= c->capacidad && !c->cerrado) {
        pthread_cond_wait(&c->cond, &c->mutex);
    }
    if (c->cerrado) {
        pthread_mutex_unlock(&c->mutex);
        error_en(0, "enviar: canal cerrado");
    }
    barrera_escritura((Obj *)c);
    c->buffer[c->fondo] = args[1];
    c->fondo = (c->fondo + 1) % c->capacidad;
    c->count++;
    pthread_cond_broadcast(&c->cond);
    pthread_mutex_unlock(&c->mutex);
    run_tomar();
    return de_nulo();
}

static Valor nativa_recibir(VM *v, int argc, Valor *args) {
    if (argc < 1 || args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_CANAL)
        error_en(0, "recibir(canal) espera un canal");
    run_soltar();   /* si no hay nada, dejar que otros corran */
    Canal *c = (Canal *)args[0].v.obj;
    pthread_mutex_lock(&c->mutex);
    while (c->count == 0 && !c->cerrado) {
        pthread_cond_wait(&c->cond, &c->mutex);
    }
    if (c->count == 0) {
        pthread_mutex_unlock(&c->mutex);
        return de_nulo();
    }
    Valor val = c->buffer[c->frente];
    c->frente = (c->frente + 1) % c->capacidad;
    c->count--;
    pthread_cond_broadcast(&c->cond);
    pthread_mutex_unlock(&c->mutex);
    run_tomar();
    return val;
}

static Valor nativa_cerrar_canal(VM *v, int argc, Valor *args) {
    if (argc < 1 || args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_CANAL)
        error_en(0, "cerrar_canal(canal) espera un canal");
    Canal *c = (Canal *)args[0].v.obj;
    pthread_mutex_lock(&c->mutex);
    c->cerrado = 1;
    pthread_cond_broadcast(&c->cond);
    pthread_mutex_unlock(&c->mutex);
    return de_nulo();
}

/* Cancelar tarea: marcar como terminada */
static Valor nativa_cancelar_tarea(VM *v, int argc, Valor *args) {
    if (argc < 1 || args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TAREA)
        error_en(0, "cancelar_tarea(tarea) espera una tarea");
    Tarea *t = (Tarea *)args[0].v.obj;
    t->terminada = 1;
    return de_nulo();
}

/* ----------------------------------------------------- servir(puerto, funcion [, anfitrion])
 *
 * Servidor HTTP de verdad: bind + listen síncronos (cuando servir() devuelve,
 * el puerto ya está escuchando) y un hilo de aceptación en segundo plano.
 * Cada petición se convierte en un diccionario
 *     {metodo, ruta, url, consulta, cabeceras, cuerpo, json}
 * y se llama a la función JP del usuario con él. La respuesta puede ser un
 * texto o un diccionario {cuerpo, estado, tipo, cabeceras, archivo} (lo que
 * produce biblioteca/web.jp). A diferencia de http_servir (por nombre de
 * función), aquí el manejador es una función/cierre de verdad: captura `este`
 * y sus upvalues.
 */

typedef struct {
    VM *v;
    VM *hijo;                /* VM propia del hilo del servidor */
    Valor manejador;
    int servidor;            /* socket ya en escucha */
} ServidorHilo;

/* Buffer crudo con malloc (no GC) para armar la respuesta fuera del cerrojo. */
typedef struct {
    char *datos;
    size_t usado, capacidad;
} BufCrudo;

static void bufc_crear(BufCrudo *b, size_t capacidad) {
    b->datos = (char *)malloc(capacidad);
    b->usado = 0;
    b->capacidad = capacidad;
    if (b->datos) b->datos[0] = '\0';
}

static void bufc_poner(BufCrudo *b, const char *texto, size_t largo) {
    if (b->usado + largo + 1 > b->capacidad) {
        while (b->usado + largo + 1 > b->capacidad) b->capacidad *= 2;
        b->datos = (char *)realloc(b->datos, b->capacidad);
    }
    memcpy(b->datos + b->usado, texto, largo);
    b->usado += largo;
    b->datos[b->usado] = '\0';
}

static void bufc_texto(BufCrudo *b, const char *texto) { bufc_poner(b, texto, strlen(texto)); }

static const char *razon_http(int estado) {
    switch (estado) {
    case 200: return "OK";
    case 201: return "Created";
    case 204: return "No Content";
    case 301: return "Moved Permanently";
    case 302: return "Found";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 500: return "Internal Server Error";
    default:  return "OK";
    }
}

static const char *tipo_por_extension(const char *ruta) {
    const char *punto = strrchr(ruta, '.');
    if (!punto) return "application/octet-stream";
    if (!strcmp(punto, ".html") || !strcmp(punto, ".htm")) return "text/html; charset=utf-8";
    if (!strcmp(punto, ".css"))  return "text/css; charset=utf-8";
    if (!strcmp(punto, ".js"))   return "text/javascript; charset=utf-8";
    if (!strcmp(punto, ".json")) return "application/json; charset=utf-8";
    if (!strcmp(punto, ".svg"))  return "image/svg+xml";
    if (!strcmp(punto, ".png"))  return "image/png";
    if (!strcmp(punto, ".jpg") || !strcmp(punto, ".jpeg")) return "image/jpeg";
    if (!strcmp(punto, ".ico"))  return "image/x-icon";
    if (!strcmp(punto, ".txt"))  return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

/* Divide "a=1&b=dos" en el dict consulta. Sin decodificar (los valores
 * llegan tal como vienen en la URL). */
static void peticion_consulta(Dicto *consulta, const char *cadena) {
    const char *p = cadena;
    while (*p) {
        const char *fin = strchr(p, '&');
        if (!fin) fin = p + strlen(p);
        const char *igual = memchr(p, '=', (size_t)(fin - p));
        if (igual && igual > p) {
            dicto_poner(consulta, nuevo_texto_largo(p, (uint32_t)(igual - p)),
                        de_texto(nuevo_texto_largo(igual + 1, (uint32_t)(fin - igual - 1))));
        } else if (fin > p) {
            dicto_poner(consulta, nuevo_texto_largo(p, (uint32_t)(fin - p)), de_texto(nuevo_texto("")));
        }
        if (!*fin) break;
        p = fin + 1;
    }
}

/* Un cuerpo que no es texto (lista o dict) sale como JSON; un texto sale tal
 * cual. Devuelve malloc que el llamador libera. */
static char *cuerpo_a_bytes(Valor cuerpo, const char **tipo, size_t *largo) {
    if (cuerpo.etiqueta == T_OBJ && cuerpo.v.obj->tipo == O_TEXTO) {
        Texto *t = (Texto *)cuerpo.v.obj;
        char *datos = (char *)malloc(t->largo + 1);
        memcpy(datos, t->datos, t->largo);
        datos[t->largo] = '\0';
        *largo = t->largo;
        return datos;
    }
    if (cuerpo.etiqueta == T_OBJ && (cuerpo.v.obj->tipo == O_LISTA || cuerpo.v.obj->tipo == O_DICTO)) {
        BufCrudo b;
        bufc_crear(&b, 256);
        Buffer jb;
        jb.datos = memoria(64);
        jb.usado = 0;
        jb.capacidad = 64;
        jb.datos[0] = '\0';
        json_escribir_valor(&jb, cuerpo);
        bufc_poner(&b, jb.datos, jb.usado);
        free(jb.datos);
        *largo = b.usado;
        if (*tipo == NULL || strcmp(*tipo, "text/plain; charset=utf-8") == 0)
            *tipo = "application/json; charset=utf-8";
        return b.datos;
    }
    char *datos = (char *)malloc(1);
    datos[0] = '\0';
    *largo = 0;
    return datos;
}

/* Bucle de aceptación del servidor. Corre en un hilo aparte hasta que el
 * proceso muere. Cada petición llama al manejador JP bajo el cerrojo global. */
static void *servidor_hilo(void *datos) {
    ServidorHilo *s = (ServidorHilo *)datos;
    vm = s->hijo;   /* este hilo corre con su propia VM */
    while (1) {
        struct sockaddr_in cliente_addr;
        socklen_t cliente_len = sizeof(cliente_addr);
        int cliente = accept(s->servidor, (struct sockaddr *)&cliente_addr, &cliente_len);
        if (cliente < 0) continue;

        size_t capacidad = 8192;
        char *buffer = (char *)malloc(capacidad);
        ssize_t leido = recv(cliente, buffer, capacidad - 1, 0);
        if (leido <= 0) { free(buffer); close(cliente); continue; }
        buffer[leido] = '\0';
        /* Leer más datos si hay Content-Length */
        char *cl_header = strstr(buffer, "Content-Length:");
        if (cl_header) {
            int content_length = atoi(cl_header + 15);
            int body_received = 0;
            char *body_start = strstr(buffer, "\r\n\r\n");
            if (body_start) body_received = leido - (int)(body_start + 4 - buffer);
            while (body_received < content_length) {
                if ((size_t)leido + 8192 + 1 > capacidad) {
                    capacidad *= 2;
                    buffer = (char *)realloc(buffer, capacidad);
                }
                ssize_t extra = recv(cliente, buffer + leido, capacidad - 1 - leido, 0);
                if (extra <= 0) break;
                leido += extra;
                buffer[leido] = '\0';
                body_start = strstr(buffer, "\r\n\r\n");
                if (body_start) body_received = leido - (int)(body_start + 4 - buffer);
            }
        }

        /* Línea de petición: "GET /ruta?consulta HTTP/1.1" */
        char metodo[16] = "GET";
        char destino[2048] = "/";
        char *linea_fin = strstr(buffer, "\r\n");
        if (linea_fin) *linea_fin = '\0';
        sscanf(buffer, "%15s %2047s", metodo, destino);
        if (linea_fin) *linea_fin = '\r';

        /* Cuerpo y cabeceras */
        char *cuerpo_inicio = strstr(buffer, "\r\n\r\n");
        size_t largo_cuerpo = 0;
        if (cuerpo_inicio) { cuerpo_inicio += 4; largo_cuerpo = strlen(cuerpo_inicio); }
        else cuerpo_inicio = (char *)"";
        char *cuerpo = (char *)malloc(largo_cuerpo + 1);
        memcpy(cuerpo, cuerpo_inicio, largo_cuerpo);
        cuerpo[largo_cuerpo] = '\0';

        /* Ruta sin consulta y consulta */
        char *signo = strchr(destino, '?');
        const char *cadena_consulta = "";
        if (signo) { *signo = '\0'; cadena_consulta = signo + 1; }

        pthread_mutex_lock(&vm_mutex);
        VM *hv = s->hijo ? s->hijo : s->v;
        vm = hv;
        run_tomar();
        Valor resultado = de_nulo();
        int fallo = 0;
        char mensaje_error[256] = "";

        /* Armamos la petición como dict {metodo, ruta, url, consulta,
         * cabeceras, cuerpo, json} y llamamos al manejador. */
        int salto_previo = hv->salto_armado;
        jmp_buf salto_anterior;
        memcpy(&salto_anterior, &hv->salto_error, sizeof(jmp_buf));
        jmp_buf salto_peticion;
        Valor *sp_peticion = vm->sp;
        if (setjmp(salto_peticion) == 0) {
            hv->salto_armado = 1;
            memcpy(&hv->salto_error, &salto_peticion, sizeof(jmp_buf));

            Dicto *consulta = nuevo_dicto();
            peticion_consulta(consulta, cadena_consulta);
            Dicto *cabeceras = nuevo_dicto();
            /* apoyados en la pila: raíces del GC mientras se arma la petición */
            *vm->sp++ = de_objeto((Obj *)consulta);
            *vm->sp++ = de_objeto((Obj *)cabeceras);
            {
                char *linea = buffer;
                char *fin_cabeceras = strstr(buffer, "\r\n\r\n");
                /* saltar la línea de petición */
                char *nl = strchr(linea, '\n');
                if (nl) linea = nl + 1;
                while (linea && linea < fin_cabeceras) {
                    char *fin = strstr(linea, "\r\n");
                    if (!fin) break;
                    char *dos_puntos = memchr(linea, ':', (size_t)(fin - linea));
                    if (dos_puntos) {
                        const char *nombre = linea;
                        size_t largo_nombre = (size_t)(dos_puntos - linea);
                        const char *valor = dos_puntos + 1;
                        while (*valor == ' ' || *valor == '\t') valor++;
                        size_t largo_valor = (size_t)(fin - valor);
                        dicto_poner(cabeceras,
                            nuevo_texto_largo(nombre, (uint32_t)largo_nombre),
                            de_texto(nuevo_texto_largo(valor, (uint32_t)largo_valor)));
                    }
                    linea = fin + 2;
                }
            }
            Dicto *peticion = nuevo_dicto();
            *vm->sp++ = de_objeto((Obj *)peticion);
            dicto_poner(peticion, nuevo_texto("metodo"), de_texto(nuevo_texto(metodo)));
            dicto_poner(peticion, nuevo_texto("ruta"), de_texto(nuevo_texto(destino)));
            dicto_poner(peticion, nuevo_texto("url"),
                        de_texto(nuevo_texto_largo(destino, (uint32_t)(strlen(destino) + strlen(cadena_consulta) + (cadena_consulta[0] ? 1 : 0)))));
            dicto_poner(peticion, nuevo_texto("consulta"), de_objeto((Obj *)consulta));
            dicto_poner(peticion, nuevo_texto("cabeceras"), de_objeto((Obj *)cabeceras));
            dicto_poner(peticion, nuevo_texto("cuerpo"), de_texto(nuevo_texto_largo(cuerpo, (uint32_t)largo_cuerpo)));

            /* json: el cuerpo parseado si parece JSON */
            Valor json = de_nulo();
            if (largo_cuerpo && (cuerpo[0] == '{' || cuerpo[0] == '[')) {
                Texto *tj = nuevo_texto_largo(cuerpo, (uint32_t)largo_cuerpo);
                *vm->sp++ = de_texto(tj); /* raíz del GC durante json_valor */
                Json j = {tj, 0};
                json = json_valor(&j);
                vm->sp--;
            }
            dicto_poner(peticion, nuevo_texto("json"), json);

            Valor pet = de_objeto((Obj *)peticion);
            resultado = llamar_valor(s->manejador, 1, &pet);
            vm->sp -= 3; /* quita peticion, cabeceras y consulta */
        } else {
            vm->sp = sp_peticion; /* el salto saltó los apoyos: la pila queda como estaba */
            fallo = 1;
            snprintf(mensaje_error, sizeof mensaje_error, "error en el manejador");
        }
        hv->salto_armado = salto_previo;
        memcpy(&hv->salto_error, &salto_anterior, sizeof(jmp_buf));
        run_soltar();
        pthread_mutex_unlock(&vm_mutex);
        free(cuerpo);

        /* Respuesta */
        int estado = 200;
        const char *tipo = NULL;
        BufCrudo cuerpo_respuesta;
        bufc_crear(&cuerpo_respuesta, 256);
        BufCrudo cabeceras_extra;
        bufc_crear(&cabeceras_extra, 64);

        if (fallo) {
            estado = 500;
            tipo = "text/plain; charset=utf-8";
            bufc_texto(&cuerpo_respuesta, mensaje_error);
        } else if (resultado.etiqueta == T_OBJ && resultado.v.obj->tipo == O_DICTO) {
            Dicto *r = (Dicto *)resultado.v.obj;
            *vm->sp++ = resultado; /* apoyado en la pila: raíz del GC mientras
                                    * se arma la respuesta (dicto_buscar asigna) */
            Valor *v_estado = dicto_buscar(r, nuevo_texto("estado"));
            if (v_estado && v_estado->etiqueta == T_INT) estado = (int)v_estado->v.entero;
            Valor *v_tipo = dicto_buscar(r, nuevo_texto("tipo"));
            if (v_tipo && v_tipo->etiqueta == T_OBJ && v_tipo->v.obj->tipo == O_TEXTO)
                tipo = ((Texto *)v_tipo->v.obj)->datos;
            Valor *v_extra = dicto_buscar(r, nuevo_texto("cabeceras"));
            if (v_extra && v_extra->etiqueta == T_OBJ && v_extra->v.obj->tipo == O_DICTO) {
                Dicto *extra = (Dicto *)v_extra->v.obj;
                for (uint32_t i = 0; i < extra->largo; i++) {
                    bufc_texto(&cabeceras_extra, extra->entradas[i].clave->datos);
                    bufc_texto(&cabeceras_extra, ": ");
                    Valor val = extra->entradas[i].valor;
                    if (val.etiqueta == T_OBJ && val.v.obj->tipo == O_TEXTO)
                        bufc_texto(&cabeceras_extra, ((Texto *)val.v.obj)->datos);
                    else if (val.etiqueta == T_INT || val.etiqueta == T_DBL) {
                        char numero[64];
                        texto_de(val, numero, sizeof numero);
                        bufc_texto(&cabeceras_extra, numero);
                    }
                    bufc_texto(&cabeceras_extra, "\r\n");
                }
            }
            Valor *v_archivo = dicto_buscar(r, nuevo_texto("archivo"));
            if (v_archivo && v_archivo->etiqueta == T_OBJ && v_archivo->v.obj->tipo == O_TEXTO) {
                const char *ruta_archivo = ((Texto *)v_archivo->v.obj)->datos;
                FILE *a = fopen(ruta_archivo, "rb");
                if (a) {
                    if (!tipo) tipo = tipo_por_extension(ruta_archivo);
                    char pedazo[4096];
                    size_t leidos;
                    while ((leidos = fread(pedazo, 1, sizeof pedazo, a)) > 0)
                        bufc_poner(&cuerpo_respuesta, pedazo, leidos);
                    fclose(a);
                } else {
                    estado = 404;
                    tipo = "text/plain; charset=utf-8";
                    bufc_texto(&cuerpo_respuesta, "no existe el archivo: ");
                    bufc_texto(&cuerpo_respuesta, ruta_archivo);
                }
            } else {
                Valor *v_cuerpo = dicto_buscar(r, nuevo_texto("cuerpo"));
                Valor cuerpo_val = v_cuerpo ? *v_cuerpo : de_texto(nuevo_texto(""));
                size_t largo_bytes = 0;
                char *bytes = cuerpo_a_bytes(cuerpo_val, &tipo, &largo_bytes);
                bufc_poner(&cuerpo_respuesta, bytes, largo_bytes);
                free(bytes);
            }
            vm->sp--;
        } else if (resultado.etiqueta == T_OBJ && (resultado.v.obj->tipo == O_LISTA)) {
            tipo = "application/json; charset=utf-8";
            Buffer jb;
            jb.datos = memoria(64); jb.usado = 0; jb.capacidad = 64; jb.datos[0] = '\0';
            json_escribir_valor(&jb, resultado);
            bufc_poner(&cuerpo_respuesta, jb.datos, jb.usado);
            free(jb.datos);
        } else {
            /* texto u otro valor: sale como texto plano (o JSON si parece) */
            char convertido[16384];
            texto_de(resultado, convertido, sizeof convertido);
            size_t largo_convertido = strlen(convertido);
                if (!tipo) {
                    if (largo_convertido && (convertido[0] == '{' || convertido[0] == '['))
                        tipo = "application/json; charset=utf-8";
                    else if (largo_convertido > 4 && (!strncmp(convertido, "<html", 5) || !strncmp(convertido, "<!DOC", 5)))
                        tipo = "text/html; charset=utf-8";
                    else
                        tipo = "text/plain; charset=utf-8";
                }
                bufc_poner(&cuerpo_respuesta, convertido, largo_convertido);
        }

        if (!tipo) tipo = "text/plain; charset=utf-8";
        BufCrudo respuesta;
        bufc_crear(&respuesta, cuerpo_respuesta.usado + 512);
        bufc_texto(&respuesta, "HTTP/1.1 ");
        {
            char linea_estado[64];
            snprintf(linea_estado, sizeof linea_estado, "%d %s\r\n", estado, razon_http(estado));
            bufc_texto(&respuesta, linea_estado);
        }
        bufc_texto(&respuesta, "Content-Type: ");
        bufc_texto(&respuesta, tipo);
        bufc_texto(&respuesta, "\r\n");
        {
            char linea_largo[64];
            snprintf(linea_largo, sizeof linea_largo, "Content-Length: %zu\r\n", cuerpo_respuesta.usado);
            bufc_texto(&respuesta, linea_largo);
        }
        {
            char linea_conexion[32] = "Connection: close\r\n\r\n";
            bufc_texto(&respuesta, linea_conexion);
        }
        if (cabeceras_extra.usado) bufc_poner(&respuesta, cabeceras_extra.datos, cabeceras_extra.usado);
        bufc_poner(&respuesta, cuerpo_respuesta.datos, cuerpo_respuesta.usado);

        size_t enviado = 0;
        while (enviado < respuesta.usado) {
            ssize_t n = send(cliente, respuesta.datos + enviado, respuesta.usado - enviado, 0);
            if (n <= 0) break;
            enviado += (size_t)n;
        }
        free(respuesta.datos);
        free(cuerpo_respuesta.datos);
        free(cabeceras_extra.datos);
        free(buffer);
        close(cliente);
    }
    return NULL;
}


/* servir(puerto, manejador [, anfitrion]): bind+listen síncronos, aceptación
 * en hilo aparte. Devuelve nulo; el programa puede seguir (p. ej. esperar()). */
static Valor nativa_servir(VM *v, int argc, Valor *args) {
    if (argc < 2 || args[0].etiqueta != T_INT || args[1].etiqueta != T_OBJ)
        error_en(0, "servir(puerto, funcion, [anfitrion]) espera entero, función");
    int puerto = (int)args[0].v.entero;
    Valor manejador = args[1];

    int servidor = socket(AF_INET, SOCK_STREAM, 0);
    if (servidor < 0) error_en(0, "servir: no se pudo crear socket");
    int opt = 1;
    setsockopt(servidor, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in direccion;
    memset(&direccion, 0, sizeof direccion);
    direccion.sin_family = AF_INET;
    direccion.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    direccion.sin_port = htons((uint16_t)puerto);
    if (bind(servidor, (struct sockaddr *)&direccion, sizeof direccion) < 0) {
        close(servidor);
        error_en(0, "servir: no se pudo hacer bind en el puerto %d", puerto);
    }
    if (listen(servidor, 128) < 0) {
        close(servidor);
        error_en(0, "servir: no se pudo escuchar");
    }

    /* El manejador vive en una global oculta para que el GC no lo suelte. */
    static int n_servidores = 0;
    char nombre_oculto[64];
    snprintf(nombre_oculto, sizeof nombre_oculto, "__servidor_%d", n_servidores++);
    definir_global(nombre_oculto, manejador);

    ServidorHilo *s = (ServidorHilo *)malloc(sizeof(ServidorHilo));
    s->v = v;
    s->hijo = vm_hija(v);
    s->manejador = manejador;
    s->servidor = servidor;
    pthread_t hilo;
    pthread_create(&hilo, NULL, servidor_hilo, s);
    pthread_detach(hilo);
    return de_nulo();
}

/* correo(destino, asunto, cuerpo): si hay JP_SMTP=host:puerto hace una
 * conversación SMTP real; si no, deja el correo como .eml en la carpeta
 * JP_CORREOS_SALIDA (por defecto correos-enviados/), para scripts y pruebas
 * sin servidor de correo. */
static Valor nativa_correo(VM *v, int argc, Valor *args) {
    (void)v;
    if (argc < 3 || args[0].etiqueta != T_OBJ || args[0].v.obj->tipo != O_TEXTO
        || args[1].etiqueta != T_OBJ || args[1].v.obj->tipo != O_TEXTO
        || args[2].etiqueta != T_OBJ || args[2].v.obj->tipo != O_TEXTO)
        error_en(0, "correo(destino, asunto, cuerpo) espera texto, texto, texto");
    const char *destino = ((Texto *)args[0].v.obj)->datos;
    const char *asunto = ((Texto *)args[1].v.obj)->datos;
    const char *cuerpo = ((Texto *)args[2].v.obj)->datos;
    const char *de = getenv("JP_CORREO_DE");
    if (!de || !*de) de = "jp@localhost";
    const char *smtp = getenv("JP_SMTP");

    if (smtp && *smtp) {
        char anfitrion[256] = "localhost";
        int puerto = 25;
        char *dos_puntos = strchr(smtp, ':');
        if (dos_puntos) {
            size_t largo = (size_t)(dos_puntos - smtp);
            if (largo >= sizeof anfitrion) largo = sizeof anfitrion - 1;
            memcpy(anfitrion, smtp, largo);
            anfitrion[largo] = '\0';
            puerto = atoi(dos_puntos + 1);
        }
        struct hostent *entidad = gethostbyname(anfitrion);
        if (!entidad) error_en(0, "correo: no conozco el host '%s'", anfitrion);
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) error_en(0, "correo: no se pudo crear socket");
        struct sockaddr_in dir;
        memset(&dir, 0, sizeof dir);
        dir.sin_family = AF_INET;
        dir.sin_port = htons((uint16_t)puerto);
        memcpy(&dir.sin_addr, entidad->h_addr_list[0], (size_t)entidad->h_length);
        if (connect(fd, (struct sockaddr *)&dir, sizeof dir) < 0) {
            close(fd);
            error_en(0, "correo: no pude conectar a %s:%d", anfitrion, puerto);
        }
        char linea[8192];
        /* simple conversación SMTP sin TLS */
        recv(fd, linea, sizeof linea - 1, 0);                     /* 220 */
        snprintf(linea, sizeof linea, "HELO localhost\r\n"); send(fd, linea, strlen(linea), 0);
        recv(fd, linea, sizeof linea - 1, 0);                     /* 250 */
        snprintf(linea, sizeof linea, "MAIL FROM:<%s>\r\n", de); send(fd, linea, strlen(linea), 0);
        recv(fd, linea, sizeof linea - 1, 0);
        snprintf(linea, sizeof linea, "RCPT TO:<%s>\r\n", destino); send(fd, linea, strlen(linea), 0);
        recv(fd, linea, sizeof linea - 1, 0);
        snprintf(linea, sizeof linea, "DATA\r\n"); send(fd, linea, strlen(linea), 0);
        recv(fd, linea, sizeof linea - 1, 0);                     /* 354 */
        snprintf(linea, sizeof linea,
            "From: %s\r\nTo: %s\r\nSubject: %s\r\n\r\n%s\r\n.\r\n", de, destino, asunto, cuerpo);
        send(fd, linea, strlen(linea), 0);
        recv(fd, linea, sizeof linea - 1, 0);                     /* 250 */
        snprintf(linea, sizeof linea, "QUIT\r\n"); send(fd, linea, strlen(linea), 0);
        close(fd);
        return de_nulo();
    }

    /* Sin SMTP: dejar el .eml en la carpeta de salida. */
    const char *carpeta = getenv("JP_CORREOS_SALIDA");
    if (!carpeta || !*carpeta) carpeta = "correos-enviados";
    mkdir(carpeta, 0755);
    static int contador = 0;
    char ruta[1024];
    snprintf(ruta, sizeof ruta, "%s/correo-%d-%d.eml", carpeta, (int)time(NULL), contador++);
    FILE *a = fopen(ruta, "w");
    if (!a) error_en(0, "correo: no pude escribir %s", ruta);
    fprintf(a, "From: %s\r\nTo: %s\r\nSubject: %s\r\n\r\n%s\r\n", de, destino, asunto, cuerpo);
    fclose(a);
    printf("correo dejado en %s\n", ruta);
    return de_nulo();
}

/* ----------------------------------------------------- Servidor HTTP */
static Valor nativa_http_servir(VM *v, int argc, Valor *args) {
    if (argc < 2 || args[0].etiqueta != T_INT || args[1].etiqueta != T_OBJ || args[1].v.obj->tipo != O_TEXTO)
        error_en(0, "http_servir(puerto, nombre_funcion) espera entero, texto");
    int puerto = (int)args[0].v.entero;
    Texto *nombre_funcion = (Texto *)args[1].v.obj;

    int servidor = socket(AF_INET, SOCK_STREAM, 0);
    if (servidor < 0) error_en(0, "http_servir: no se pudo crear socket");

    int opt = 1;
    setsockopt(servidor, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in direccion;
    memset(&direccion, 0, sizeof(direccion));
    direccion.sin_family = AF_INET;
    direccion.sin_addr.s_addr = INADDR_ANY;
    direccion.sin_port = htons(puerto);

    if (bind(servidor, (struct sockaddr *)&direccion, sizeof(direccion)) < 0) {
        close(servidor);
        error_en(0, "http_servir: no se pudo hacer bind en puerto %d", puerto);
    }
    if (listen(servidor, 128) < 0) {
        close(servidor);
        error_en(0, "http_servir: no se pudo escuchar");
    }

    /* Bucle de aceptación (bloqueante, corre hasta que se mata el proceso) */
    while (1) {
        struct sockaddr_in cliente_addr;
        socklen_t cliente_len = sizeof(cliente_addr);
        int cliente = accept(servidor, (struct sockaddr *)&cliente_addr, &cliente_len);
        if (cliente < 0) continue;

        char buffer[8192];
        ssize_t leido = recv(cliente, buffer, sizeof(buffer) - 1, 0);
        if (leido <= 0) { close(cliente); continue; }
        buffer[leido] = '\0';
        /* Leer más datos si hay Content-Length */
        char *cl_header = strstr(buffer, "Content-Length:");
        if (cl_header) {
            int content_length = atoi(cl_header + 15);
            int body_received = 0;
            char *body_start = strstr(buffer, "\r\n\r\n");
            if (body_start) {
                body_start += 4;
                body_received = leido - (body_start - buffer);
            }
            while (body_received < content_length && leido < (ssize_t)(sizeof(buffer) - 1)) {
                ssize_t extra = recv(cliente, buffer + leido, sizeof(buffer) - 1 - leido, 0);
                if (extra <= 0) break;
                leido += extra;
                buffer[leido] = '\0';
                if (body_start) body_received = leido - (body_start - buffer);
            }
        }

        /* Parsear request line: "GET /path HTTP/1.1" */
        char metodo[16] = "GET";
        char ruta[1024] = "/";
        char *linea_fin = strstr(buffer, "\r\n");
        if (linea_fin) *linea_fin = '\0';
        sscanf(buffer, "%15s %1023s", metodo, ruta);
        if (linea_fin) *linea_fin = '\r';

        /* Leer body (para POST) */
        char *body_start = strstr(buffer, "\r\n\r\n");
        if (body_start) { body_start += 4; }
        else { body_start = ""; }

        pthread_mutex_lock(&vm_mutex);
        vm = v;

        /* Llamar a la función JP handler(metodo, ruta, body) */
        JP_Value *args[3];
        JP_Value *arg_metodo = NULL, *arg_ruta = NULL, *arg_body = NULL;
        jp_value_new_text(v, metodo, strlen(metodo), &arg_metodo);
        jp_value_new_text(v, ruta, strlen(ruta), &arg_ruta);
        jp_value_new_text(v, body_start, strlen(body_start), &arg_body);
        args[0] = arg_metodo;
        args[1] = arg_ruta;
        args[2] = arg_body;

        JP_Value *resultado = NULL;
        JP_Error err;
        JP_Status st = jp_call(v, nombre_funcion->datos, (JP_Value *const *)args, 3, &resultado, &err);

        char respuesta_body[8192] = "";
        if (st == JP_OK && resultado) {
            const char *texto = NULL;
            /* Obtener texto del resultado */
            JP_Value *texto_val = resultado;
            if (texto_val->valor.etiqueta == T_OBJ && texto_val->valor.v.obj->tipo == O_TEXTO) {
                texto = ((Texto *)texto_val->valor.v.obj)->datos;
            }
            if (texto) snprintf(respuesta_body, sizeof respuesta_body, "%s", texto);
        }

        pthread_mutex_unlock(&vm_mutex);

        /* Enviar respuesta HTTP */
        char respuesta[16384];
        int len_body = strlen(respuesta_body);
        /* Detectar tipo de contenido */
        const char *content_type = "text/plain; charset=utf-8";
        if (strncmp(respuesta_body, "<html", 5) == 0 ||
            strncmp(respuesta_body, "<!DOCTYPE", 9) == 0)
            content_type = "text/html; charset=utf-8";
        else if (respuesta_body[0] == '{' || respuesta_body[0] == '[')
            content_type = "application/json; charset=utf-8";
        snprintf(respuesta, sizeof respuesta,
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: %s\r\n"
            "Content-Length: %d\r\n"
            "Connection: close\r\n"
            "\r\n"
            "%s", content_type, len_body, respuesta_body);
        send(cliente, respuesta, strlen(respuesta), 0);
        close(cliente);

        if (arg_metodo) jp_value_release(v, arg_metodo);
        if (arg_ruta) jp_value_release(v, arg_ruta);
        if (arg_body) jp_value_release(v, arg_body);
        if (resultado) jp_value_release(v, resultado);
    }
    close(servidor);
    return de_nulo();
}

static void instalar_nativas_estandar(JP_VM *v) {
    (void)v;
    instalar_nativa("muestra", -1, nativa_imprime);
    instalar_nativa("imprime", -1, nativa_imprime);
    instalar_nativa("longitud", 1, nativa_longitud);
    instalar_nativa("entero", 1, nativa_entero);
    instalar_nativa("numero", 1, nativa_numero);
    instalar_nativa("texto", 1, nativa_texto);
    instalar_nativa("tipo", 1, nativa_tipo);
    instalar_nativa("siguiente", 1, nativa_siguiente);
    instalar_nativa("raiz", 1, nativa_raiz);
    instalar_nativa("absoluto", 1, nativa_absoluto);
    instalar_nativa("piso", 1, nativa_piso);
    instalar_nativa("techo", 1, nativa_techo);
    instalar_nativa("redondear", -1, nativa_redondear);
    instalar_nativa("log", -1, nativa_log);
    instalar_nativa("exp", 1, nativa_exp);
    instalar_nativa("seno", 1, nativa_seno);
    instalar_nativa("sigmoide", 1, nativa_sigmoide);
    instalar_nativa("producto_punto", 2, nativa_producto_punto);
    instalar_nativa("promedio", 1, nativa_promedio);
    instalar_nativa("mediana", 1, nativa_mediana);
    instalar_nativa("norma", 1, nativa_norma);
    instalar_nativa("forma", 1, nativa_forma);
    instalar_nativa("crear_matriz", -1, nativa_crear_matriz);
    instalar_nativa("identidad", 1, nativa_identidad);
    instalar_nativa("transponer", 1, nativa_transponer);
    instalar_nativa("sumar_matrices", 2, nativa_sumar_matrices);
    instalar_nativa("restar_matrices", 2, nativa_restar_matrices);
    instalar_nativa("multiplicar_matrices", 2, nativa_multiplicar_matrices);
    instalar_nativa("escalar_matriz", 2, nativa_escalar_matriz);
    instalar_nativa("matriz_vector", 2, nativa_matriz_vector);
    instalar_nativa("sumar_vectores", 2, nativa_sumar_vectores);
    instalar_nativa("restar_vectores", 2, nativa_restar_vectores);
    instalar_nativa("multiplicar_vectores", 2, nativa_multiplicar_vectores);
    instalar_nativa("matriz_aplicar", 2, nativa_matriz_aplicar);
    instalar_nativa("resumen", 1, nativa_resumen);
    instalar_nativa("distancia", 2, nativa_distancia);
    instalar_nativa("softmax", 1, nativa_softmax);
    instalar_nativa("coseno", 1, nativa_coseno);
    instalar_nativa("potencia", 2, nativa_potencia);
    instalar_nativa("minimo", -1, nativa_minimo);
    instalar_nativa("maximo", -1, nativa_maximo);
    instalar_nativa("sumar", -1, nativa_sumar);
    instalar_nativa("pi", 0, nativa_pi);
    instalar_nativa("reloj", 0, nativa_reloj);
    instalar_nativa("aleatorio", 0, nativa_aleatorio);
    instalar_nativa("azar", 1, nativa_azar);
    instalar_nativa("mayusculas", 1, nativa_mayusculas);
    instalar_nativa("minusculas", 1, nativa_minusculas);
    instalar_nativa("recortar", 1, nativa_recortar);
    instalar_nativa("contiene", 2, nativa_contiene);
    instalar_nativa("agregar", 2, nativa_agregar);
    instalar_nativa("invertir", 1, nativa_invertir);
    instalar_nativa("unir", -1, nativa_unir);
    instalar_nativa("rango", -1, nativa_rango);
    instalar_nativa("argumentos", 0, nativa_argumentos);
    instalar_nativa("salir", -1, nativa_salir);
    instalar_nativa("enumerar", -1, nativa_enumerar);
    instalar_nativa("zip", -1, nativa_zip);
    instalar_nativa("a_diccionario", 1, nativa_a_diccionario);
    instalar_nativa("_externo_llamar", -1, nativa_externo_llamar);
    instalar_nativa("reservar", 1, nativa_reservar);
    instalar_nativa("liberar", 1, nativa_liberar);
    instalar_nativa("leer_entero", 1, nativa_leer_entero);
    instalar_nativa("escribir_entero", 2, nativa_escribir_entero);
    instalar_nativa("leer_puntero", 1, nativa_leer_puntero);
    instalar_nativa("escribir_puntero", 2, nativa_escribir_puntero);
    instalar_nativa("leer_texto", 1, nativa_leer_texto);
    instalar_nativa("rebanada", -1, nativa_rebanada);
    instalar_nativa("leer", -1, nativa_leer);
    instalar_nativa("claves", 1, nativa_claves);
    instalar_nativa("valores", 1, nativa_valores);
    instalar_nativa("elementos", 1, nativa_elementos);
    instalar_nativa("tiene", 2, nativa_tiene);
    instalar_nativa("separar", -1, nativa_separar);
    instalar_nativa("reemplazar", 3, nativa_reemplazar);
    instalar_nativa("subtexto", -1, nativa_subtexto);
    instalar_nativa("sublista", -1, nativa_sublista);
    instalar_nativa("letra", 2, nativa_letra);
    instalar_nativa("empezar_con", 2, nativa_empezar_con);
    instalar_nativa("terminar_con", 2, nativa_terminar_con);
    instalar_nativa("buscar", 2, nativa_buscar);
    instalar_nativa("repetir", 2, nativa_repetir);
    instalar_nativa("indice_de", 2, nativa_indice_de);
    instalar_nativa("insertar", 3, nativa_insertar);
    instalar_nativa("quitar", -1, nativa_quitar);
    instalar_nativa("eliminar", 2, nativa_eliminar);
    instalar_nativa("esperar", -1, nativa_esperar);
    instalar_nativa("leer_archivo", 1, nativa_leer_archivo);
    instalar_nativa("escribir_archivo", 2, nativa_escribir_archivo);
    instalar_nativa("agregar_archivo", 2, nativa_agregar_archivo);
    instalar_nativa("existe_archivo", 1, nativa_existe_archivo);
    instalar_nativa("tamano_archivo", 1, nativa_tamano_archivo);
    instalar_nativa("lista_archivos", 1, nativa_lista_archivos);
    instalar_nativa("json_leer", 1, nativa_json_leer);
    instalar_nativa("json_texto", 1, nativa_json_texto);
    instalar_nativa("mapear", 2, nativa_mapear);
    instalar_nativa("filtrar", 2, nativa_filtrar);
    instalar_nativa("reducir", -1, nativa_reducir);
    instalar_nativa("para_cada", 2, nativa_para_cada);
    instalar_nativa("ordenar", -1, nativa_ordenar);
    instalar_nativa("svg_linea", -1, nativa_svg_linea);
    instalar_nativa("svg_rectangulo", -1, nativa_svg_rectangulo);
    instalar_nativa("svg_circulo", -1, nativa_svg_circulo);
    instalar_nativa("svg_texto", -1, nativa_svg_texto);
    instalar_nativa("svg_lineas", -1, nativa_svg_lineas);
    instalar_nativa("svg_camino", -1, nativa_svg_camino);
    instalar_nativa("crear_svg", -1, nativa_crear_svg);
    instalar_nativa("guardar_svg", 2, nativa_guardar_svg);
    instalar_nativa("leer_csv", 1, nativa_leer_csv);
    instalar_nativa("leer_csv_texto", 1, nativa_leer_csv_texto);
    instalar_nativa("escribir_csv", 2, nativa_escribir_csv);
    instalar_nativa("convertir_csv", 1, nativa_convertir_csv);
    instalar_nativa("plataforma", 0, nativa_plataforma);
    instalar_nativa("buscar_patron", 2, nativa_buscar_patron);
    instalar_nativa("coincide_patron", 2, nativa_coincide_patron);
    instalar_nativa("encontrar_patrones", 2, nativa_encontrar_patrones);
    instalar_nativa("reemplazar_patron", 3, nativa_reemplazar_patron);
    instalar_nativa("separar_patron", 2, nativa_separar_patron);
    instalar_nativa("http_get", 1, nativa_http_get);
    instalar_nativa("http_post", 2, nativa_http_post);
    instalar_nativa("http_servir", 2, nativa_http_servir);
    instalar_nativa("iniciar_tarea", -1, nativa_iniciar_tarea);
    instalar_nativa("esperar_tarea", 1, nativa_esperar_tarea);
    instalar_nativa("tarea_terminada", 1, nativa_tarea_terminada);
    instalar_nativa("cancelar_tarea", 1, nativa_cancelar_tarea);
    instalar_nativa("crear_canal", -1, nativa_crear_canal);
    instalar_nativa("enviar", 2, nativa_enviar);
    instalar_nativa("recibir", 1, nativa_recibir);
    instalar_nativa("cerrar_canal", 1, nativa_cerrar_canal);
    instalar_nativa("servir", -1, nativa_servir);
    instalar_nativa("correo", 3, nativa_correo);
    instalar_nativa("canal", -1, nativa_crear_canal);
    instalar_nativa("tarea", -1, nativa_iniciar_tarea);
}

/* El ejecutable de línea de comandos se compila con -DJP_RUNTIME_LIB para
 * que `libjp` no arranque su propia máquina: la API pública es solo bibliotecas. */
#ifndef JP_RUNTIME_LIB
int main(int argc, char **argv) {
    const char *ruta = NULL;
    int modo_info = 0;
    int indice_ruta = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--info") == 0) modo_info = 1;
        else if (strcmp(argv[i], "--version") == 0) {
            printf("jpvm 0.1 (motor nativo de JP)\n");
            return 0;
        } else if (!ruta) {
            ruta = argv[i];
            indice_ruta = i;
        }
    }
    JP_VM *instancia = (JP_VM *)calloc(1, sizeof(JP_VM));
    if (!instancia) return 70;
    JP_Status estado = jp_vm_create(&instancia, NULL);
    if (estado != JP_OK) { jp_vm_destroy(instancia); return 70; }
    int argc_programa = 0;
    if (indice_ruta > 0 && indice_ruta + 1 < argc) argc_programa = argc - indice_ruta - 1;
    if (argc_programa > 0) jp_vm_set_args(instancia, argc_programa, (const char *const *)(argv + indice_ruta + 1), NULL);

    if (!ruta && !(jp_chunk_embebido != NULL)) {
        jp_vm_destroy(instancia);
        fprintf(stderr, "uso: jpvm [--info] programa.jpb|programa.jp\n");
        return 64;
    }

    jmp_buf salto_cli;
    instancia->salto_armado = 1;
    memcpy(&instancia->salto_error, &salto_cli, sizeof(jmp_buf));
    if (setjmp(instancia->salto_error) != 0) {
        instancia->salto_armado = 0;
        fflush(stdout);
        fprintf(stderr, "Error de ejecución: %s\n", instancia->error);
        if (instancia->linea_error) imprimir_linea_fuente(instancia->linea_error);
        jp_vm_destroy(instancia);
        return 65;
    }

    uint8_t *blob = NULL;
    size_t largo = 0;
    if (ruta && es_fuente_jp(ruta)) {
        /* .jp: el frontend en C lo compila aquí mismo, sin Python */
        size_t largo_fuente = 0;
        char *fuente = leer_fuente(ruta, &largo_fuente);
        if (!fuente) {
            instancia->salto_armado = 0;
            jp_vm_destroy(instancia);
            fprintf(stderr, "jpvm: no se pudo leer '%s'\n", ruta);
            return 66;
        }
        JpBlob compilado = {0};
        char error[512];
        if (!jp_compilar(fuente, largo_fuente, ruta, &compilado, error, sizeof error)) {
            instancia->salto_armado = 0;
            jp_vm_destroy(instancia);
            fflush(stdout);
            fprintf(stderr, "jp: %s\n", error);
            free(fuente);
            return 65;
        }
        free(fuente);
        blob = compilado.datos;
        largo = compilado.largo;
    } else if (!ruta) {
        /* binario independiente: el bytecode viene embebido en el ejecutable */
        blob = (uint8_t *)jp_chunk_embebido;
        largo = (size_t)jp_chunk_largo;
    } else if (!cargar(ruta, &blob, &largo)) {
        instancia->salto_armado = 0;
        jp_vm_destroy(instancia);
        fprintf(stderr, "jpvm: no se pudo leer '%s'\n", ruta);
        return 66;
    }
    JP_Status est = preparar_programa(blob, largo);
    if (est != JP_OK) {
        instancia->salto_armado = 0;
        jp_vm_destroy(instancia);
        fflush(stdout);
        fprintf(stderr, "jpvm: %s\n", instancia->error);
        return 65;
    }
    instalar_nativas_estandar(instancia);

    if (modo_info) {
        mostrar_info(instancia->funciones);
        instancia->salto_armado = 0;
        jp_vm_destroy(instancia);
        return 0;
    }

    est = jp_ejecutar_blob(instancia, &(JpBlob){ .datos = blob, .largo = largo });
    instancia->salto_armado = 0;
    if (est != JP_OK) {
        jp_vm_destroy(instancia);
        fflush(stdout);
        fprintf(stderr, "Error de ejecución: %s\n", instancia->error);
        if (instancia->linea_error) imprimir_linea_fuente(instancia->linea_error);
        return 65;
    }
    jp_vm_destroy(instancia);
    free(blob);
    fflush(stdout);
    return 0;
}
#endif /* JP_RUNTIME_LIB */
