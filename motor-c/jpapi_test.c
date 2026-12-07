/* Test de la API pública `libjp` (Fase 1): dos VMs aisladas, evaluación,
 * valores, errores y funciones anfitrionas registradas desde C.
 *
 *   gcc -O2 -std=c11 -DJP_RUNTIME_LIB -I../include -o jpapi \
 *       jpvm.c ast.c parser.c lexer.c compilar.c jpapi_test.c -lm -ldl
 */

#include <stdio.h>
#include <jp.h>

static int fallos = 0;

#define CHK(cond)                                                        \
    do {                                                                 \
        if (!(cond)) {                                                   \
            printf("FALLO: %s (linea %d)\n", #cond, __LINE__);           \
            fallos += 1;                                                 \
        }                                                                \
    } while (0)

static JP_Status host_doblar(JP_VM *v, int argc, JP_Value *const *argv, JP_Value **result, void *userdata) {
    (void)argc;
    (void)userdata;
    int64_t numero = 0;
    JP_Status est = jp_value_as_int(v, argv[0], &numero);
    if (est != JP_OK) return est;
    JP_Value *valor = NULL;
    JP_Status est2 = jp_value_new_int(v, (int64_t)numero * 2, &valor);
    if (est2 != JP_OK) { if (result) *result = NULL; return est2; }
    if (result) *result = valor;
    return JP_OK;
}

int main(void) {
    JP_Error error;

    /* ---- versiones y capacidades ---- */
    CHK(jp_api_version() == 1);
    CHK(jp_runtime_capabilities() == (JP_CAP_MULTI_VM | JP_CAP_BYTECODE | JP_CAP_HOST_FUNCTIONS |
                                     JP_CAP_FFI | JP_CAP_VALUE_HANDLES));

    /* ---- VM 1: eval, tipos de valor y errores ---- */
    JP_VM *vm = NULL;
    CHK(jp_vm_create(&vm, &error) == JP_OK);
    CHK(jp_vm_create(NULL, &error) == JP_ERROR_ARGUMENT);

    JP_Value *valor = NULL;
    JP_Status est = jp_eval(vm, "2 + 3", 5, &valor, &error);
    double numero = 0;
    JP_Status est_d = jp_value_as_double(vm, valor, &numero);
    CHK(est == JP_OK);
    CHK(jp_value_as_double(vm, valor, &numero) == JP_OK);
    CHK(numero == 5.0);
    jp_value_release(vm, valor);

    JP_Value *entero = NULL;
    CHK(jp_value_new_int(vm, 7, &entero) == JP_OK);
    int64_t entero_c = 0;
    CHK(jp_value_as_int(vm, entero, &entero_c) == JP_OK);
    CHK(entero_c == 7);
    jp_value_release(vm, entero);

    JP_Value *texto = NULL;
    CHK(jp_value_new_text(vm, "hola", 4, &texto) == JP_OK);
    const char *cadena = NULL;
    size_t largo = 0;
    CHK(jp_value_as_text(vm, texto, &cadena, &largo) == JP_OK);
    CHK(largo == 4 && cadena[0] == 'h');
    JP_ValueType tipo_texto = jp_value_type(vm, texto);
    jp_value_release(vm, texto);
    CHK(tipo_texto == JP_VALUE_TEXT);

    est = jp_eval(vm, "2 +", 0, &valor, &error);
    CHK(est == JP_ERROR_PARSE);
    est = jp_eval(vm, "imprime(variable_que_no_existe)", 0, &valor, &error);
    CHK(est == JP_ERROR_RUNTIME);

    jp_vm_destroy(vm);

    /* ---- VM 2: función anfitrión registrada y llamada desde JP ---- */
    JP_VM *vm2 = NULL;
    JP_Value *resultado = NULL;
    CHK(jp_vm_create(&vm2, &error) == JP_OK);
    JP_Status est_reg = jp_register_host_function(vm2, "doblar", host_doblar, NULL, NULL, &error);
    CHK(est_reg == JP_OK);
    est = jp_eval(vm2, "doblar(21)", 0, &resultado, &error);
    CHK(est == JP_OK);
    numero = 0;
    CHK(jp_value_as_double(vm2, resultado, &numero) == JP_OK);
    CHK(numero == 42.0);
    jp_value_release(vm2, resultado);
    CHK(jp_unregister_host_function(vm2, "doblar", &error) == JP_OK);
    jp_vm_destroy(vm2);

    if (fallos == 0) {
        printf("jpapi: todos los checks pasaron\n");
        return 0;
    }
    printf("jpapi: %d check(s) fallaron\n", fallos);
    return 1;
}
