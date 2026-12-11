# JP — un pequeño lenguaje de programación en español 🇪🇸

**JP** es un lenguaje de programación hecho desde cero, con palabras clave en
español y una sintaxis pensada para ser **lo más fácil posible**:

- ✍️ Sin paréntesis obligatorios: `si edad >= 18 { ... }`
- 📝 Una sola línea sin llaves: `si 1 < 2: imprime("sí")`
- 🇪🇸 Palabras en español con alias: `variable`, `funcion`, `devuelve`, `imprime`
- 🔢 Rangos inclusivos intuitivos: `para i en 1..5` (con paso: `1..10 paso 3`)
- 💬 Comillas simples o dobles: `'hola'` y `"hola"`
- 📦 Diccionarios: `variable d = {clave: valor}` y acceso `d.clave`
- 🌐 Internet incluido: `http_get`, `json_leer`, bots de Telegram en 10 líneas
- 🧠 Funciones como valores: `mapear(lista, funcion(x) { devuelve x * 2 })`
- 🎯 Decisiones claras: `elegir n { caso 1 { ... } sino { ... } }`
- 🛡️ Errores que no tumban el programa: `intenta { ... } atrapa error { ... }`
- ⚡ Azúcar cómodo: `x += 1`, `2 ** 10`, `promedio *= 2`
- 📦 Módulos (v1.6): `importar "utilidades.jp" como util` y `util.doble(2)`
- 🎁 Extras v1.6: valores por defecto, desestructuración `[a, b] = [b, a]`, `lanzar` y `finalmente`
- 🧩 Clases (v1.7): `clase Persona { funcion iniciar(n) { este.nombre = n } }`, con herencia (`hereda`)
- 🔤 Texto en español de verdad (v1.30): `longitud("Maturín")` es 7 y `mayusculas("ñandú")` es `ÑANDÚ`, también en el motor en C

```
                                  ┌─ [--nativo: JIT a x86-64 para funciones numéricas]
código → Lexer → Parser → AST → [Compilador] → bytecode → [VM] → resultado
                            └─ [--turbo: evalúa todo y cachea]
                            └─ (--interprete: AST → ejecución)
```

Desde la v0.4 el programa se **compila a bytecode** y se ejecuta en una máquina
virtual (threaded code por cierres). Con `--nativo`, las funciones numéricas
se compilan además a **código de máquina x86-64** y la CPU las ejecuta
directamente (con recursión nativa y convención SysV). El intérprete de árbol
original sigue disponible con `python -m jp --interprete archivo.jp`.

## Uso

```bash
cd jp-lang

# Ejecutar un archivo
python -m jp ejemplos/hola.jp

# Ejecutar código directo
python -m jp -c 'muestra("hola" + " " + "mundo")'

# REPL interactivo
python -m jp

# Modo turbo: programas puros corren en microsegundos (cache total)
python -m jp --turbo ejemplos/benchmark-grande.jp
```

O instálalo como comando global:

```bash
pip install .          # o pip install -e . para trabajar en el lenguaje
jp ejemplos/hola.jp
```

El paquete incluye la biblioteca (`biblioteca/`) y las fuentes del motor en C
dentro del wheel, así que un `pip install` deja un JP completo: `jp --c`
compila el motor la primera vez que se usa (necesita `cc`/`gcc`, una vez) y
lo guarda en la caché del usuario. `jp --proyecto nombre` crea un proyecto con
su carpeta de pruebas ya conectada.

📘 **[JP en 20 minutos](docs/jp-en-20-minutos.md)** — tutorial completo, y
📚 **[referencia de la biblioteca](docs/referencia.md)** — las 149 funciones
nativas con su firma.
📊 **[JP frente a Python y otros lenguajes](docs/comparacion.md)** — qué gana,
qué pierde y con qué números medidos.
🗺️ **[Plan de cobertura total](docs/roadmap-cobertura.md)** — cómo JP llega a
servir para lo que sirven Python, Node, C++, Go y Rust, fase por fase y con
una puerta medible en cada una.

## El lenguaje

Los ejemplos clásicos con paréntesis y llaves siguen funcionando (compatibilidad
hacia atrás), pero la forma fácil es la recomendada. Véase `ejemplos/facil.jp`.

### Variables

```jp
variable x = 10          # 'var' también vale
variable nombre = "Ana"
variable lista = [1, 2, 3]
x = x + 1
```

### Condiciones — sin paréntesis y con `:` para una línea

```jp
variable edad = 20
si edad >= 18 {
    imprime("adulto")
} sino si edad >= 13: imprime("adolescente")   # una sola línea, sin llaves
sino: imprime("niño")
```

### Bucles — rangos inclusivos `1..10`, con `romper` y `continuar`

```jp
para i en 1..5 { imprime(i) }     # 1,2,3,4,5 (¡inclusivo!)
para i en 5..1: imprime(i)        # 5,4,3,2,1 (¡al revés también!)
para f en ["a", "b"]: imprime(f)  # listas
variable cuenta = 0
mientras cuenta > 0: cuenta = cuenta - 1

mientras verdadero {                # menús y juegos
    variable opcion = leer("> ")
    si opcion == "salir": romper
    si opcion == "": continuar
    imprime("dijiste:", opcion)
}
```

### Funciones

```jp
funcion doble(n) {       # 'fun' también vale
    devuelve n * 2        # 'retorna' también vale
}
imprime(doble(21))       # => 42
```

Una función también es un valor que se escribe en el momento (anónima):

```jp
variable triple = funcion(x) { devuelve x * 3 }
variable fs = [funcion(x) { devuelve x + 1 }, triple]
imprime(fs[1](5))        # => 15
```

### Módulos, valores por defecto y más (v1.6)

```jp
importar "utilidades.jp" como util     # otro archivo, ejecutado una sola vez
imprime(util.doble(21))                # sus funciones ven SUS globales

funcion saluda(nombre, saludo = "Hola") { devuelve saludo + ", " + nombre }
imprime(saluda("Ana"))                 # Hola, Ana

variable [a, b] = [1, 2]               # desestructuración
[a, b] = [b, a]                        # intercambio sin variable temporal

para i, valor en ["x", "y"] { imprime(i, valor) }        # posición y valor
para clave, valor en {a: 1} { imprime(clave, valor) }    # en diccionarios

intenta { lanzar "fallo mío" } atrapa e { imprime(e) } finalmente { imprime("siempre") }
```

`lanzar expr` crea un error propio atrapable; `finalmente` se ejecuta
siempre (haya error o no, y antes de que un `devuelve` salga de la función).
Dentro del `atrapa`, el error es el texto de siempre y además trae campos:
`e.tipo` (`"division_por_cero"`, `"usuario"`...), `e.mensaje` y `e.linea`.

### Clases y objetos (v1.7)

```jp
clase Persona {
    funcion iniciar(nombre, edad = 0) { este.nombre = nombre; este.edad = edad }
    funcion saludar() { devuelve "Hola, soy " + este.nombre }
}
clase Empleado hereda Persona {          # herencia con 'hereda'
    funcion saludar() { devuelve "Soy " + este.nombre + ", empleado" }
}
variable p = Persona("Ana", 30)
imprime(p.saludar(), p.edad)             # los campos se crean en 'iniciar'
```

El constructor se llama `iniciar`; dentro de los métodos, `este` es el
objeto. Para IA trae además `sigmoide(x)` y `producto_punto(a, b)` rápidas
(mira `ejemplos/ia-perceptron.jp`: un perceptrón que es una clase), `jp
--check archivo.jp` comprueba la sintaxis sin ejecutar, y `para i en 1..N`
ya no crea la lista entera en memoria.

### Elegir (switch) — sin caída entre casos

```jp
variable opcion = 2
elegir opcion {
    caso 1 { imprime("uno") }
    caso 2, 3 { imprime("dos o tres") }    # varios valores por caso
    caso 4: imprime("cuatro")              # y también de una línea
    sino { imprime("otro") }               # opcional
}
```

Se ejecuta **un solo** bloque: el primero que coincide (no hay `romper` que
recordar) y, si ninguno coincide, el `sino`. Compara con la igualdad de JP
(`1 == verdadero` es falso) y los valores se evalúan en orden, de arriba abajo.

### Generadores — valores uno a uno (F2)

```jp
funcion cuadrados(n) {
    variable i = 1
    mientras i <= n {
        producir i * i      # cede un valor y se suspende aquí
        i = i + 1
    }
}

variable g = generar cuadrados(3)   # crea el generador (no corre nada)
para v en g { imprime(v) }          # 1, 4, 9 — perezoso, uno a uno

siguiente(g)                        # también se consume a mano; nulo al terminar
```

`generar f(...)` crea un generador de una función que tiene `producir`. El
cuerpo no corre hasta que alguien pide un valor (con `para ... en` o con
`siguiente(gen)`), y un `romper` a mitad deja el resto sin calcular. Los
erros del cuerpo salen en el `siguiente()` que los tocó, así que
`intenta/atrapa` funciona alrededor.

### Intentar / atrapar — los errores se pueden manejar

```jp
intenta {
    variable x = 10 / 0
} atrapa error {
    imprime("algo salió mal:", error)   # "algo salió mal: división por cero"
}
imprime("y el programa sigue 🎉")

funcion dividir(a, b) {
    intenta { devuelve a / b } atrapa e { devuelve "no se puede" }
}
```

Atrapa los errores de ejecución (división por cero, índices fuera de rango,
archivos, variables sin definir, tipos equivocados...). El nombre del error
solo existe dentro del bloque `atrapa`, y se puede omitir:

```jp
intenta { variable datos = leer_archivo("no-existe.txt") } atrapa { imprime("ups") }
```

`romper`, `continuar` y `devuelve` **no** son errores: siguen su camino normal.

### Rangos con paso

```jp
para i en 0..20 paso 5 { imprime(i) }   # 0, 5, 10, 15, 20
imprime(10..1 paso 4)                   # => [10, 6, 2]
imprime(1..9 paso 4)                    # => [1, 5, 9]
```

El paso es una magnitud (mayor que 0); la dirección la deciden los extremos,
así que `10..1 paso 4` baja sin sorpresas. `paso` solo es palabra clave dentro
de un rango: `variable paso = 2` sigue siendo un nombre válido.

### Potencia y asignación compuesta

```jp
2 ** 10          # => 1024
2 ** -1          # => 0.5
-2 ** 2          # => -4   (la potencia liga más que el menos unario)
2 ** 3 ** 2      # => 512  (asocia a la derecha)

variable vidas = 3
vidas -= 1       # vidas = vidas - 1
vidas *= 2       # vidas = vidas * 2
variable total = 0
para n en 1..10 { total += n }          # acumuladores cómodos
precios["pan"] += 0.5                   # también con listas[i] y d.clave
```

### Orden superior — funciones que reciben funciones

```jp
mapear([1, 2, 3], funcion(x) { devuelve x * 2 })          # => [2, 4, 6]
filtrar(1..10, funcion(x) { devuelve x % 2 == 0 })        # => [2, 4, 6, 8, 10]
reducir([1, 2, 3, 4], funcion(a, b) { devuelve a + b }, 0) # => 10
para_cada(["a", "b"], funcion(x) { imprime(x) })
ordenar(["bbb", "a"], funcion(x) { devuelve x.longitud() }) # => ["a", "bbb"]
```

Aceptan lo mismo que un `para ... en` (listas, texto, diccionarios y números)
y también existen como métodos: `[3, 1].ordenar()`, `"abc".mapear(f)`...
Se pueden encadenar para escribir tuberías de datos legibles:

```jp
variable caros = filtrar(gastos, funcion(g) { devuelve g.costo > 5 })
imprime(mapear(caros, funcion(g) { devuelve g.nombre }))
```

### Números y cadenas

```jp
"hola" + " " + "mundo"   # => "hola mundo"
'hola' + 42               # comillas simples o dobles
"ab" * 3                  # => "ababab"
[1, 2] + [3]              # => [1, 2, 3]
lista[0]                  # indexar
lista[-1]                 # índice negativo = desde el final
```

### Interpolación — las dobles incrustan expresiones

```jp
variable nombre = "mundo"
variable edad = 25
"hola {nombre}!"                      # => "hola mundo!"
"en 10 años tendrás {edad + 10}"      # => "en 10 años tendrás 35"
"{2 * 3 + 1}"                         # => "7" (cualquier expresión)
"escape: \{esto no interpola}"        # => "escape: {esto no interpola}"
'crudo: {nombre}'                     # => "crudo: {nombre}" (simples = literales)
```

### Métodos de valor — las funciones viven en el propio valor

```jp
"hola".mayusculas()              # => "HOLA"
"  jp  ".recortar()              # => "jp"
"a,b,c".separar(",")             # => ["a", "b", "c"]
"banana".reemplazar("na", "NA")  # => "baNANA"
"banana".subtexto(1, 3)          # => "an"
"banana".letra(0)                # => "b"
"hola".contiene("ol")            # => verdadero
"hola mundo".longitud()          # => 10

variable lista = [1, 2]
lista.agregar(3)                 # => [1, 2, 3]
lista.contiene(2)                # => verdadero

variable d = {nombre: "jp", edad: 1}
d.claves()                       # => ["nombre", "edad"]
d.tiene("edad")                  # => verdadero
```

De la v1.3 hay bastantes más: `lista.ordenar()`, `lista.mapear(f)`,
`lista.sumar()`, `texto.empezar_con("ho")`, `d.valores()`, `d.elementos()`...
Los métodos viven en texto, listas y diccionarios; las matemáticas son
funciones normales (`raiz(x)`, `absoluto(x)`, `redondear(x, 2)`).

Son las mismas funciones de la librería estándar: `t.mayusculas()` es
`mayusculas(t)`. En diccionarios la clave gana sobre el método: con
`d = {claves: 99}`, `d.claves` sigue devolviendo 99.

## Librería estándar

| Función | Descripción |
|---------|-------------|
| `imprime(...)` / `muestra(...)` | Imprime valores separados por espacio |
| `longitud(x)` | Longitud de cadena o lista |
| `entero(x)` | Convierte a entero |
| `numero(x)` | Convierte a decimal |
| `texto(x)` | Convierte a texto |
| `rango(a[, b[, c]])` | Lista exclusiva: `rango(1, 5)` = 1,2,3,4 |
| `leer([mensaje])` | Lee una línea de entrada del usuario |
| `azar(n)` | Número al azar entre 1 y n (¡para juegos!) |
| `tiene(c, k)` | ¿Existe la clave/elemento en dict, lista o texto? |
| `claves(d)` | Lista de claves de un diccionario |
| `esperar(s)` | Pausa en segundos (bots) |
| `http_get(url)` | Petición HTTP GET, devuelve el texto |
| `http_post(url, cuerpo)` | HTTP POST (dict/lista → JSON automático) |
| `json_leer(t)` / `json_texto(v)` | Leer/generar JSON |
| `telegram_leer(token)` | Mensajes nuevos de Telegram |
| `telegram_responder(token, de, texto)` | Responder en Telegram |
| **Texto** | |
| `mayusculas(t)` / `minusculas(t)` | Mayúsculas / minúsculas |
| `recortar(t)` | Quita espacios de los extremos |
| `separar(t[, sep])` | Divide en lista: `separar("a,b", ",")` → `["a", "b"]` |
| `unir(lista[, sep])` | Une una lista en texto |
| `contiene(donde, que)` | ¿Está? (texto, lista o dict) |
| `reemplazar(t, a, b)` | Reemplaza en texto |
| `subtexto(t, ini[, fin])` | Pedazo de texto (soporta negativos) |
| `letra(t, i)` | Letra en posición `i` (soporta negativos) |
| `agregar(lista, v)` | Agrega al final de una lista |
| `reloj()` | Segundos (monotónicos) para cronometrar: `reloj() - reloj()` |
| **Matemáticas** | |
| `absoluto(x)` | Valor absoluto |
| `raiz(x)` | Raíz cuadrada |
| `potencia(a, b)` | `a` elevado a `b` (como `a ** b`) |
| `piso(x)` / `techo(x)` | Redondea hacia abajo / hacia arriba |
| `redondear(x[, dec])` | Redondeo de escuela: `redondear(2.5)` = 3 |
| `log(x[, base])` | Logaritmo (natural por defecto) |
| `minimo(...)` / `maximo(...)` | Menor/mayor de números o de una lista |
| `sumar(lista)` | Suma todos los números de una lista |
| `pi()` | 3.14159... |
| `aleatorio()` | Decimal al azar entre 0 y 1 |
| **Funciones y datos** | |
| `tipo(x)` | "número", "texto", "lista", "diccionario", "booleano", "nulo", "función" |
| `mapear(sec, f)` | Aplica `f` a cada elemento: devuelve lista nueva |
| `filtrar(sec, f)` | Deja los elementos donde `f` es verdad |
| `reducir(sec, f[, inicio])` | Acumula de izquierda a derecha en un solo valor |
| `para_cada(sec, f)` | Llama a `f` por cada elemento (por sus efectos) |
| `ordenar(sec[, clave])` | Copia ordenada (con función clave opcional) |
| `invertir(lista_o_texto)` | Copia al revés (no modifica el original) |
| `indice_de(sec, v)` / `buscar(t, sub)` | Posición de un valor, o -1 si no está |
| `insertar(lista, i, v)` | Inserta en la posición `i` (devuelve la lista) |
| `quitar(lista[, i])` | Quita por posición (la última si no se indica) y devuelve el elemento |
| `eliminar(lista, v)` | Quita la primera aparición de un valor (¿estaba?) |
| `empezar_con(t, pre)` / `terminar_con(t, suf)` | ¿Empieza/termina así? |
| `repetir(t, n)` | `"ab"` * 3 = `"ababab"` (también listas) |
| `unir(lista[, sep])` | Une una lista en texto |
| `elementos(d)` / `valores(d)` | Pares `[clave, valor]` / lista de valores de un diccionario |
| **Archivos** | |
| `leer_archivo(ruta)` | Lee un archivo de texto |
| `escribir_archivo(ruta, t)` | Crea/sobreescribe (UTF-8) |
| `agregar_archivo(ruta, t)` | Añade al final |
| `existe_archivo(ruta)` | ¿Existe? |
| `tamano_archivo(ruta)` | Tamaño en bytes |
| `lista_archivos(carpeta)` | Lista de nombres |

## Conectada a internet (v0.3)

Cualquier API REST queda al alcance: HTTP + JSON + diccionarios trabajan juntos.
Solo la librería estándar de Python (cero dependencias).

```jp
# Leer JSON de una API
variable datos = json_leer(http_get("https://api.ejemplo.com/datos"))
imprime(datos["nombre"])

# Enviar a Discord con un webhook (1 línea)
http_post("https://discord.com/api/webhooks/TU_WEBHOOK", {content: "¡Hola desde JP!"})

# Bot de Telegram completo: ejemplos/bot-telegram.jp
#   (o prueba la lógica sin internet con ejemplos/api-json.jp)
```

## Errores amigables

```
Error de sintaxis: se esperaba ')' tras los argumentos, pero se encontró '2'
    --> línea 3, columna 22
    3 | muestra(1 2)
      |                     ^
```

## En tu editor

JP trae su propio servidor de lenguaje y una gramática de tree-sitter, así
que el editor puede avisar de los errores mientras escribes, autocompletar y
mostrar la ayuda de cada función.

**Servidor LSP** (diagnósticos, autocompletado, ayuda):

```bash
jp lsp          # o: python -m jp lsp
```

Habla JSON-RPC por stdio, como cualquier servidor LSP. En VS Code (extensión
genérica como *GLSP* o *LSP client*) basta apuntar el comando a `jp lsp`; en
Neovim, `vim.lsp.start({ cmd = { "jp", "lsp" } })`.

**Gramática tree-sitter** (`tree-sitter-jp/`) para resaltado y plegado:

```bash
cd tree-sitter-jp
tree-sitter generate     # ya viene generado en src/parser.c
```

Trae `queries/highlights.scm`, `queries/locals.scm` y `queries/folds.scm`.
Los editores que ya entienden tree-sitter (Helix, Zed, Neovim, Emacs) solo
necesitan registrar el directorio como gramática de `source.jp`.

Comprobar que la gramática sigue sana (lo hace CI en Linux, que tiene `gcc`):

```bash
cd tree-sitter-jp
tree-sitter parse ../ejemplos/*.jp --quiet   # falla si algún ejemplo da ERROR
python comprobar_queries.py                  # nodos y campos que existen
```

## Estructura del proyecto

```
jp-lang/
├── jp/
│   ├── __init__.py      # versión y docstring
│   ├── __main__.py      # python -m jp
│   ├── tokens.py        # tipos de token y palabras clave
│   ├── errores.py       # errores con línea y puntero
│   ├── lexer.py         # fuente -> tokens
│   ├── arbol.py         # nodos del AST
│   ├── parser.py        # tokens -> AST (con plegado de constantes)
│   ├── bytecode.py      # opcodes + chunk
│   ├── compilador.py    # AST -> bytecode
│   ├── vm.py            # máquina virtual (threaded code)
│   ├── nativo.py        # JIT: mini-ensamblador x86-64 + mmap RWX (SSE2 incl.)
│   ├── turbo.py         # evaluación total + cache .jpc
│   ├── interprete.py    # AST -> ejecución (modo --interprete)
│   ├── red.py           # HTTP, JSON, bots (urllib estándar)
│   ├── lsp.py           # servidor LSP: diagnósticos, completado, ayuda
│   └── cli.py           # CLI + REPL
├── tests/
│   ├── test_jp.py       # lenguaje completo (81 tests)
│   ├── test_vm.py       # paridad VM vs árbol (32 tests)
│   ├── test_v13.py      # elegir, intenta, paso, **, += y orden superior (72)
│   ├── test_motor_c.py  # paridad del motor en C con los motores de Python (252 en total)
│   └── test_lsp.py      # el servidor LSP responde a initialize/didOpen/completion/hover
├── docs/
│   ├── jp-en-20-minutos.md   # tutorial (sus bloques se ejecutan en CI)
│   ├── comparacion.md        # JP frente a otros lenguajes, con números
│   ├── roadmap-cobertura.md  # plan por fases para cubrir otros dominios
│   └── referencia.md         # generada por herramientas/referencia.py
├── tree-sitter-jp/      # gramática + queries + parser generado
├── pruebas/cobertura/   # un programa-puerta por dominio (ver roadmap-cobertura.md)
├── herramientas/
│   ├── cobertura.py     # qué dominios corren de verdad, con el motivo de los que no
│   ├── benchmark.py     # rendimiento contra la línea base (10% de margen)
│   ├── paridad.py       # Python vs C sobre todos los ejemplos
│   ├── referencia.py    # regenera docs/referencia.md
│   └── tutorial.py      # ejecuta los bloques del tutorial
├── ejemplos/            # programas de muestra .jp
│   ├── funcional.jp     # funciones anónimas y orden superior
│   ├── seguro.jp        # intenta/atrapa en acción
│   └── calculadora.jp   # elegir + intenta + leer (interactiva)
└── pyproject.toml       # para instalar el comando jp
```

## Los cinco motores

JP trae cinco formas de ejecutar el mismo código, con la misma semántica
(la paridad está garantizada por tests):

| Motor | Bandera | Cómo ejecuta tu código | Fuerte | Límite |
|---|---|---|---|---|
| Árbol | `--interprete` | Recorre el AST sentencia a sentencia | Es el "código fuente" del lenguaje; la referencia de verdad | El más lento |
| **VM** | *(por defecto)* | Bytecode + threaded code (cierres compilados) | Todo el lenguaje, siempre correcto | Vive dentro de Python |
| **JIT** | `--nativo` | Compila funciones numéricas a **x86-64 real** | 19–73x más rápido que Python en cálculo | Solo enteros/decimales; ≤3 parámetros; lo demás va a la VM |
| **Turbo** | `--turbo` | Evalúa todo en compilación y cachea la salida | Microsegundos en corridas repetidas | Solo programas puros (sin `leer`, `azar`, red, archivos, `reloj`) |
| ⚡ **C (nativo)** | `--c` | Compila a bytecode **.jpb** y lo ejecuta una VM en C11 **sin dependencias** | Corre todo el programa (bucles incluidos), es un binario independiente, entiende todo el lenguaje (diccionarios, métodos, `intenta`, `elegir`, orden superior, archivos y JSON) y le gana a CPython | Le falta la red (`http_get`/`http_post`, bots) y los enteros de más de 64 bits |

### El motor en C: independiente de verdad

El resto de los motores vive dentro de Python. El motor en C no: es un
**binario autónomo** (solo libc, como CPython) que ejecuta bytecode compilado.
No necesita Python para correr un programa JP.

```bash
make -C motor-c                              # compila el motor (una vez, 2 segundos)

python -m jp --c programa.jp                 # ejecuta con el motor en C
python -m jp --compilar programa.jp          # -> programa.jp.jpb (bytecode nativo)
python -m jp --bytecode programa.jp          # lo desensambla, para mirar adentro
python -m jp --binario programa.jp -o prog   # -> ./prog: ELF independiente
./motor-c/jpvm programa.jp.jpb               # el motor a pelo
./prog                                        # el binario: ni Python ni JP
```

Si un programa usa algo que el motor en C todavía no implementa, el compilador
se **niega con un mensaje claro** y `--c` sigue con el motor de Python: nunca
hay resultados silenciosamente distintos. (Los enteros de más de 64 bits
también se rechazan, porque Python usa precisión arbitraria y el nativo no.)

El motor se compila solo en GitHub Actions (`.github/workflows/motor-c.yml`)
en cada push: corre la suite completa, compara la salida de los 29 ejemplos
Python vs C y publica `jpvm` (más binarios de ejemplo autónomos) como
**artefacto descargable** del workflow.

### Números medidos (misma máquina, Linux x86-64, Python 3.12)

| Programa | Árbol | VM | JIT | Turbo | **C** | Python |
|---|---|---|---|---|---|---|
| `benchmark.jp` (while 1M + fib(22)) | 11,3 s | **6,7 s** | parcial: fib nativo, bucle en VM | 1ª ≈ VM → luego µs | **0,046 s** | 0,29 s |
| `benchmark-grande.jp` (while 5M + fib(25)) | — | ≈35 s (1ª) | — | 1ª ≈35 s → **0,0086 ms** después | 0,228 s | 1,32 s |
| `benchmark-nativo.jp` (5M + fib(25) + armónica 2M) | — | 39,9 s | **0,104 s** | no aplica (usa `reloj()`) | 0,233 s | 2,16 s |
| Micro: suma 10M + fib(32) | — | 41,1 s | 44,7 / 36,2 ms (por función) | — | **0,481 s** | 0,813 s |
| Micro: armónica 10M (flotantes) | — | 29,0 s | 63,9 ms | — | **0,487 s** | 1,140 s |

Y contra los grandes, con el mismo `benchmark.jp` (bucle de 1M + fib(22),
mejor de 5 corridas, Linux x86-64, gcc 15):

| Motor | Tiempo | Comparación |
|---|---|---|
| **JP (motor en C)** | **0,041 s** | — |
| CPython 3.12 | 0,110 s | 2,7x más lento |
| Node (V8) | 0,607 s | 14,8x más lento |

Lecturas honestas: el motor en C **le gana a CPython en bucles y en flotantes
(1,7x y 2,3x)** y es **60–85x más rápido que la VM de Python**; el JIT sigue
siendo el más rápido en micro-kernels numéricos puros (compila a máquina de
verdad, sin despacho), pero solo cubre funciones numéricas y necesita Python
para existir; el turbo gana en *runtime* a todo (el trabajo se hace una vez).

```bash
python -m jp archivo.jp                      # VM (recomendado para todo)
python -m jp --interprete archivo.jp         # árbol (referencia)
python -m jp --nativo archivo.jp             # JIT para cálculo numérico
python -m jp --turbo archivo.jp              # cache total para programas puros
python -m jp --c archivo.jp                  # motor en C (independiente de Python)
python -m jp --binario archivo.jp -o prog    # te da un ejecutable propio
```

La paridad se comprueba sola: `python herramientas/paridad.py` compila cada
ejemplo y compara la salida del motor en C contra la del motor de Python.

## Próximos pasos posibles

- Websockets (bots de Discord en vivo)
- El motor en C ya cubre clases, tipos, módulos, finalmente, SVG, CSV y patrones; lo que queda fuera es el host (red, servidores, SQLite, procesos)
- Bootstrapping: reescribir el intérprete... ¡en el propio JP!

## Estado

v1.30.0 — **español de verdad en el motor en C** (ver `CHANGELOG.md`). Nuevo:

- 🔤 **UTF-8 por caracteres**: `longitud`, `letra`, `subtexto`,
  `invertir`, `buscar`, `texto[i]` y `para c en texto` dejan de contar
  bytes; `mayusculas`/`minusculas` entienden tildes y la ñ.
- 🖼️ **SVG, 📊 CSV, 🔎 patrones y `plataforma()` nativos**: 18 nativas
  nuevas en C (103 en total). `grafica.jp` genera un SVG idéntico byte a
  byte al de Python. Paridad: **29 idénticos, 0 fallos**.

v1.29.0 — **módulos en C** (ver `CHANGELOG.md`). Nuevo:

- 📚 **`importar` también en el motor en C**: varios archivos viven
  en un mismo .jpb con sus propios globales; hay también `lanzar`,
  `finalmente` y todo el paquete de matrices. La paridad sube a 26
  ejemplos idénticos, 0 fallos.

v1.28.0 — **cobertura** (ver `CHANGELOG.md`). Nuevo:

- 📊 **`jp --cobertura programa.jp`**: qué líneas llegaron a correr y
  cuáles no, con rangos («Sin ejecutar: líneas 3-5, 9»).

v1.27.0 — **tipos en C** (ver `CHANGELOG.md`). Nuevo:

- 🏷️ **Tipos opcionales también en el motor en C**: `ejemplos/tipos.jp`
  produce la misma salida (y los mismos errores) en los tres motores;
  la paridad sube a 25 ejemplos idénticos.

v1.26.0 — **desestructurar en C** (ver `CHANGELOG.md`). Nuevo:

- 🧩 **`para a, b en` y `[a, b] = ...` también en nativo**: la
  paridad de ejemplos sube a 24 idénticos, 0 fallos.

v1.25.0 — **clases en C** (ver `CHANGELOG.md`). Nuevo:

- 🏛️ **Clases en el motor en C**: herencia, `este`, métodos ligados y
  valores por defecto de parámetros corren también en nativo;
  `ejemplos/clases.jp` coincide byte a byte con Python. De paso, la
  v1.24.1 cazó con AddressSanitizer un segfault del GC en C.

v1.24.0 — **revisor** (ver `CHANGELOG.md`). Nuevo:

- 🔍 **`jp --revisar`**: análisis estático (sin declarar, sin usar,
  asignar sin `variable`) con salida lista para CI.

v1.23.0 — **tipos** (ver `CHANGELOG.md`). Nuevo:

- 🏷️ **Tipos opcionales**: `funcion f(a: numero): numero` y
  `variable x: numero = 3` se comprueban al ejecutar en ambos motores,
  con errores que dicen qué se esperaba (`ejemplos/tipos.jp`).

v1.22.0 — **en paralelo** (ver `CHANGELOG.md`). Nuevo:

- ⚡ **Concurrencia real**: `iniciar_proceso` / `esperar_proceso` lanzan
  procesos que corren a la vez (3×1 s de sueño = 1 s en total).

v1.21.0 — **paquetes** (ver `CHANGELOG.md`). Nuevo:

- 📦 **Ecosistema**: `jp --instalar github:usuario/repo` instala paquetes
  JP (carpeta con `paquete.json`) y se usan con `importar "@paquete"`.
  El primero ya existe: `jp --instalar github:SoyJuanPiece/jp-lenguage/paquetes/saludos`.
  También `jp --paquetes` y `jp --quitar-paquete`.

v1.20.0 — **proyecto** (ver `CHANGELOG.md`). Nuevo:

- 📦 **`jp --proyecto nombre`**: un proyecto JP nuevo con programa,
  pruebas que ya pasan y LEEME con ideas — de cero a corriendo en un
  comando.

v1.19.0 — **web completa** (ver `CHANGELOG.md`). Nuevo:

- 🌐 **Web de verdad**: archivos estáticos con `app.estatico(...)` y
  respuestas `{archivo: ruta}`, y cliente serio `pedir(...)` que
  devuelve `{estado, cuerpo, json, cabeceras}` sin lanzar por un 404.

v1.18.0 — **formateador** (ver `CHANGELOG.md`). Nuevo:

- ✨ **`jp --formatear [--en-sitio]`**: todo el código con el mismo
  estilo, sin discutir (idempotente sobre los 45 `.jp` del repo;
  pierde los comentarios, el parser aún no los conserva).

v1.17.0 — **depurador** (ver `CHANGELOG.md`). Nuevo:

- 🐞 **`jp --depurar`**: paso a paso por tu programa — ver variables
  (`v x`), evaluar expresiones en vivo (`e x + 1`), puntos de
  interrupción (`p 12`) y continuar (`c`), todo en español.

v1.16.0 — **nativo seguro** (ver `CHANGELOG.md`). Nuevo:

- ⚙️ **`??` y `?.` también en el motor en C** (opcode
  `SALTO_NO_NULO_MANTENER`): lo de la v1.14 ya no cae a Python, corre
  nativo con salida idéntica.

v1.15.0 — **pruébalo** (ver `CHANGELOG.md`). Nuevo:

- ✅ **Pruebas en JP para JP**: `biblioteca/pruebas.jp` (`afirmar_igual`,
  `afirmar_casi`, `afirmar_error`...) y el comando **`jp --probar`**, que
  descubre `pruebas/` y `*_prueba.jp` y sale con 0/1. El repo ya trae las
  suyas en `pruebas/mates_prueba.jp`.

v1.14.0 — **sin nulos** (ver `CHANGELOG.md`). Nuevo:

- 🛟 **Operadores anti-nulo**: `dato ?? "defecto"` (solo el nulo dispara
  el defecto, con cortocircuito) y `usuario?.direccion?.ciudad` (si algo
  es nulo por el camino, todo da nulo sin explotar). En árbol y VM; el
  motor en C avisa y cae a Python (`ejemplos/acceso-seguro.jp`).

v1.13.0 — **persistencia** (ver `CHANGELOG.md`). Nuevo:

- 🗄️ **SQLite de verdad**: `abrir_bd`, `bd_consultar` (lista de
  diccionarios, directa a una `Tabla`), `bd_ejecutar` con parámetros
  seguros y `bd_cerrar`. Web + gráficos + datos guardados: pila completa.

v1.12.0 — **gráficos** (ver `CHANGELOG.md`). Nuevo:

- 🎨 **Gráficas SVG sin salir de JP**: primitivas `svg_*` en el motor y
  `grafica_barras`, `grafica_lineas`, `grafica_pastel` en JP puro
  (`biblioteca/graficas.jp`). `ejemplos/grafica.jp` crea dos SVG reales.

v1.11.0 — **web pro** (ver `CHANGELOG.md`). Nuevo:

- 🕸️ **Mini-framework web en JP puro** (`biblioteca/web.jp`): rutas con
  `:parámetros`, intermediarios (claves, registro), `web.json`,
  `web.pagina`, `web.redirigir` y 404 en JSON — un mini-Flask escrito en JP
  (`biblioteca/ejemplo-web.jp`, y sin red en `ejemplos/web-rutas.jp`).
- 📨 El servidor lee el JSON del cuerpo solo (`peticion.json`) y acepta
  `cabeceras` propias en la respuesta.

v1.10.0 — **web** (ver `CHANGELOG.md`). Nuevo:

- 🌐 **Servidor web propio**: `servir(8080, atender)` sirve páginas y APIs
  JSON (petición como diccionario, respuesta texto o `{cuerpo, estado}`).
  JP ya crea servidores, no solo los consume: `biblioteca/ejemplo-servidor.jp`.
- 🔐 **Seguridad**: `hash_texto` (SHA-256 y familia), `codificar64`, `id_unico()`.

v1.9.0 — **datos** (ver `CHANGELOG.md`). Nuevo:

- 🗃️ **CSV + clase `Tabla`** estilo pandas: `leer_csv` convierte tipos solo
  y `biblioteca/tabla.jp` filtra, ordena, agrupa y agrega columnas
  (`ejemplos/datos.jp` con `ejemplos/ventas.csv`).
- ⚙️ **La biblioteca entra al motor en C**: `sigmoide`, `producto_punto`,
  `promedio`, `mediana`, `norma`, `distancia` y `softmax` ya corren en el
  binario `jpvm` sin Python, con salida idéntica.

v1.8.0 — **la biblioteca** (ver `CHANGELOG.md` y `biblioteca/LEEME.md`).
JP trae ahora **120 funciones nativas** y módulos en JP puro, con la misma
salida en el árbol y en la VM (310 tests, 11 nuevos):

- 📚 **51 nativas nuevas** (la `statistics`, el mini-NumPy, las fechas, el
  sistema y los regex de Python, en español): `promedio`, `mediana`,
  `percentil`, `multiplicar_matrices`, `softmax`, `norma`, `fecha_actual`,
  `formatear_fecha`, `plataforma`, `ejecutar`, `buscar_patron`,
  `coincide_patron`... Multiplicar matrices 40×40 sale ~580x más rápido que
  el triple bucle escrito en JP (medido: 0,14 s contra 78 s).
- 🐍 **`biblioteca/` en JP puro**: `mates`, `texto`, `listas`,
  `colecciones` (`Pila`, `Cola`, `Conjunto`) y una `RedNeuronal` multicapa
  con backprop que aprende el XOR (`biblioteca/ia.jp`). Se usan con
  `importar "../biblioteca/ia.jp" como ia`, como cualquier módulo tuyo.

v1.7.0 — **objetos** (ver `CHANGELOG.md`). Nuevo, con la misma salida en el
árbol y en la VM (299 tests, 19 nuevos):

- 🧩 **Clases con herencia**: `clase`, `hereda`, `este`, constructor `iniciar`
  (con valores por defecto) y métodos como valores. También importadas
  desde módulos. Ejemplo: `ejemplos/clases.jp`.
- 🏷️ **Errores con campos**: `e.tipo`, `e.mensaje`, `e.linea` en el `atrapa`.
- 🤖 **Kit de IA**: `sigmoide()` y `producto_punto()` nativos (~1,7× más
  rápidos que el bucle en JP) y rangos perezosos en `para` (sin crear la
  lista: ~4 MB para 3M de vueltas). El perceptrón ahora es una clase.
- 🔎 **`jp --check`**: sintaxis sin ejecutar.
- El motor en C y el JIT aún no tienen las clases: se **niegan con un
  mensaje claro** y el CLI sigue con el motor de Python.

v1.6.0 — **programas que se componen** (ver `CHANGELOG.md`). Nuevo, con la
misma salida en el árbol y en la VM (280 tests, 28 nuevos de paridad):

- 📦 **Módulos**: `importar "utilidades.jp" como util` → `util.doble(2)`
  (también sin `como`); cada módulo se ejecuta una vez, con sus propios
  globales, y los ciclos se detectan. Ejemplo: `ejemplos/modulos.jp`.
- 🎁 **Valores por defecto** (`funcion f(a, b = 2)`), **desestructuración**
  (`variable [a, b] = [1, 2]`, `[a, b] = [b, a]`), **`para i, valor en lista`**
  y **`para clave, valor en diccionario`**, **`lanzar "error"`** y
  **`finalmente`** (corre siempre, también antes de un `devuelve`).
- 🔁 **Recursión unificada**: 6000 llamadas en los dos motores (el árbol ya no
  corta antes que la VM) y arreglo del lexer para `lista[0]=1` sin espacios.
- 🤖 Ejemplo de IA sin librerías: `ejemplos/ia-perceptron.jp` aprende la tabla OR.
- El motor en C y el JIT aún no tienen lo nuevo de esta versión: se **niegan
  con un mensaje claro** y el CLI sigue con el motor de Python.

v1.5.0 — **el motor en C entiende todo el lenguaje**. Nuevo:

- ⚡ El motor nativo (`motor-c/jpvm`, C11 sin dependencias) ya soporta
  **diccionarios**, **métodos de valor** (`"x".mayusculas()`, `lista.agregar(v)`),
  **`elegir/caso`**, **`intenta/atrapa`** (con niveles de protección por
  llamada: un error capturado dentro de un callback no corrompe la pila) y
  **orden superior** (`mapear`, `filtrar`, `reducir`, `para_cada`, `ordenar`),
  además de archivos y JSON. 63 nativas en C.
- 🧪 Arnés de paridad: **20 ejemplos idénticos, 0 fallos**; solo quedan fuera
  `bot-telegram` y `discord-webhook` (esperan `http_get/post` y telegram).
- 🐛 Dos bugs de paridad corregidos por el camino: los parámetros que una
  función anidada captura no se convertían en celda (`funcional.jp` se caía
  con un fallo de segmentación) y el oráculo de Python truncaba la salida en
  silencio cuando un callback atrapaba un error con `intenta`.
- 🤖 CI en GitHub Actions: compila el motor (gcc y clang), corre los 252 tests
  y publica `jpvm` como artefacto.

v1.3.0 — **más expresivo y a prueba de errores**. Nuevo:

- 🎯 `elegir` / `caso` / `sino`: decisiones de varios caminos, sin caída
  entre casos y con varios valores por caso (`caso 2, 3 { ... }`).
- 🛡️ `intenta { ... } atrapa error { ... }`: los errores de ejecución se
  capturan (con nombre o anónimos) y el programa sigue. `romper`, `continuar`
  y `devuelve` atraviesan el `intenta` sin confundirse con errores.
- 🧠 Funciones anónimas (`funcion(x) { ... }`) como valores, con closures,
  y orden superior: `mapear`, `filtrar`, `reducir`, `para_cada` y `ordenar`
  con clave (también como métodos).
- 🔢 `paso` en los rangos: `para i en 0..20 paso 5`, `10..1 paso 4`.
- ⚡ `**` (potencia) y `+= -= *= /= %=` (asignación compuesta) con variables,
  `lista[i]` y `d.clave`.
- 🧮 Librería estándar ampliada: matemáticas (`raiz`, `absoluto`, `redondear`,
  `piso`, `techo`, `log`, `minimo`, `maximo`, `sumar`, `pi`, `aleatorio`),
  texto (`empezar_con`, `terminar_con`, `buscar`, `repetir`), listas
  (`ordenar`, `invertir`, `indice_de`, `insertar`, `quitar`, `eliminar`) y
  `tipo(x)`, `valores(d)`, `elementos(d)`.
- 🐛 Un bug de paridad de la VM: `devuelve` dentro de un `para` corrompía la
  pila (el árbol funcionaba). La VM ahora restaura el alto de pila al volver
  de una función. Detectado y cubierto con tests.

Todo implementado en **los dos motores** (árbol y VM) con paridad total,
más tests y ejemplos nuevos (`ejemplos/funcional.jp`, `ejemplos/seguro.jp`,
`ejemplos/calculadora.jp`). 245 tests.

v1.2.0 — **métodos de valor**: `"texto".mayusculas()`, `lista.agregar(x)`,
`d.claves()`... las funciones de la librería estándar ahora también se
llaman sobre el propio valor (`t.mayusculas()` es `mayusculas(t)`).
Disponibles en los dos motores (árbol y VM) con paridad total, y en
diccionarios la clave siempre gana sobre el método. 173 tests.

v1.1.0 — **interpolación de strings**: `"hola {nombre}, tienes {edad + 10}"
` incrusta cualquier expresión entre llaves en las cadenas con comillas
dobles (las simples quedan como literales crudos, y `\{` escapa).
Implementada en las 8 capas (lexer trocea y empalma tokens, parser,
intérprete, opcode INTERPOLAR en la VM) con paridad total. 162 tests.

v1.0.0 — **IA en JP puro**: `ejemplos/red-neuronal.jp` es una red neuronal
2-4-1 con backpropagation completa, y `ejemplos/red-profunda.jp` va más
lejos: arquitectura GENÉRICA configurada por la lista `capas` (2-4-4-1 por
defecto, prueba cambiarla), matrices construidas en runtime y
backpropagation que recorre cualquier profundidad. Ambas aprenden XOR
escritas solo con JP (listas, dicts, bucles, `exp`).

v0.9.0 — **benchmark nativo oficial**: `ejemplos/benchmark-nativo.jp`
(auto-cronometrado con la nueva nativa `reloj()`). El MISMO programa:

| Motor | Tiempo | vs Python (2,16s) |
|---|---|---|
| VM de bytecode | 39,9 s | 18x más lento |
| **JIT `--nativo`** | **0,104 s** | **21x más rápido** |

Carga: suma de 5M + fib(25) + armónica de 2M — resultados idénticos bit a bit
en ambos motores y contra Python.

v0.8.0 — **flotantes en el JIT** (`--nativo`): si una función usa `/` o
literales con punto, el lote compila a SSE2 double (`movsd`, `addsd`...,
constantes en pool RIP-relativo, args SysV por `xmm0-2`). Suma armónica de
10M: **JP 63,9 ms vs Python 2.907,9 ms = 45x más rápido**, resultado
idéntico al dígito.

v0.7.0 — **JIT nativo** (`--nativo`): compila funciones numéricas JP a código
de máquina x86-64 (ensamblador propio, mmap RWX, llamadas SysV, recursión
nativa) y las ejecuta la CPU directamente. fib(32): 19x · suma 10M: 73x.

**JP le gana a Python en raw loop numérico.** Lo que no califica (strings,
I/O, demasiadas variables) corre en la VM normal, siempre correcta. 152 tests.

v0.6.0 — **modo turbo** (`--turbo`): si un programa es puro (sin teclado, red,
archivos ni azar), JP lo evalúa completo una vez, cachea la salida (`.jpc`)
y las ejecuciones siguientes son microsegundos (≈152.000x en runtime).

v0.5.0 — `romper`/`continuar`, nativas de **texto** y de **archivos** (agenda
persistente incluida como ejemplo), con paridad total VM↔árbol.

143 tests en verde. v0.4.0 — **máquina virtual de bytecode**: el programa se
compila una vez y se ejecuta sobre pila con frames iterativos, closures
reales y threaded code. Rendimiento en `ejemplos/benchmark.jp` (while de 1M
+ fib(22) recursivo):

| Versión | Tiempo | Nota |
|---|---|---|
| v0.2 (árbol) | 14.4s | línea base |
| v0.3 (árbol optimizado) | 13.4s | plegado + despacho por tipo |
| v0.4 (**VM**) | **6.7s** | ~2x vs v0.3 · 1.7x A/B mismo momento |

El camino VM/árbol se compara con `python -m jp --interprete`. La semántica es
idéntica en ambos motores (los tests de paridad lo garantizan). El siguiente
salto vendría de locales por slots y opcodes especializados.
Hecho con cariño desde cero.
