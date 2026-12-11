"""Parser de JP: convierte la lista de tokens en un AST.

Descenso recursivo con niveles de precedencia:
    asignacion < o < y < igualdad < comparacion < termino < factor < unario < llamada < primario
"""

from __future__ import annotations

from .arbol import (
    Nodo,
    NodoAsignacion,
    NodoAsignacionLista,
    NodoAsignarIndice,
    NodoBinario,
    NodoBloque,
    NodoBooleano,
    NodoCadena,
    NodoClase,
    NodoDeclaracionLista,
    NodoDeclaracionVar,
    NodoDiccionario,
    NodoElegir,
    NodoExpresion,
    NodoFuncion,
    NodoIntentar,
    NodoImportar,
    NodoIndice,
    NodoLanzar,
    NodoLista,
    NodoLlamada,
    NodoMientras,
    NodoNumero,
    NodoNulo,
    NodoPara,
    NodoPrograma,
    NodoRango,
    NodoInterpolacion,
    NodoRomper,
    NodoContinuar,
    NodoRetorna,
    NodoProducir,
    NodoGenerar,
    NodoSi,
    NodoUnario,
    NodoVariable,
)
from .errores import ErrorSintaxis
from .tokens import TToken, Token


# Palabras clave que también sirven como claves de diccionario (ej: {y: 1})
# o después de un punto (ej: d.no), igual que en Python o JavaScript.
_TIPOS_ANOTABLES = {
    "numero", "entero", "texto", "booleano", "lista", "diccionario",
    "funcion", "nulo", "cualquiera", "puntero",
}

_CLAVES_VALIDAS = {
    TToken.IDENTIFICADOR,
    TToken.SI,
    TToken.EN,
    TToken.Y,
    TToken.O,
    TToken.NO,
}

# Asignación compuesta: token -> operador. 'x += e' se convierte en 'x = x + e'.
_OPERADORES_COMPUESTOS = {
    TToken.MAS_IGUAL: "+",
    TToken.MENOS_IGUAL: "-",
    TToken.POR_IGUAL: "*",
    TToken.ENTRE_IGUAL: "/",
    TToken.MODULO_IGUAL: "%",
}


class Parser:
    def __init__(self, tokens: list[Token]):
        self.tokens = tokens
        self.pos = 0
        # Sentencias extra que una producción debe emitir: `externo` declara N
        # funciones donde va una sola sentencia (igual que en el parser C).
        self._pendientes: list[Nodo] = []

    # ---------- helpers ----------

    def _actual(self) -> Token:
        return self.tokens[self.pos]

    def _avanzar(self) -> Token:
        token = self.tokens[self.pos]
        if token.tipo != TToken.FIN_DE_ARCHIVO:
            self.pos += 1
        return token

    def _coincide(self, *tipos: TToken) -> Token | None:
        if self._actual().tipo in tipos:
            return self._avanzar()
        return None

    def _esperar(self, tipo: TToken, mensaje: str) -> Token:
        if self._actual().tipo == tipo:
            return self._avanzar()
        actual = self._actual()
        raise ErrorSintaxis(f"{mensaje}, pero se encontró {actual.lexema!r}", actual.linea, actual.columna)

    def _error(self, mensaje: str) -> "ErrorSintaxis":
        actual = self._actual()
        return ErrorSintaxis(f"{mensaje}, pero se encontró {actual.lexema!r}", actual.linea, actual.columna)

    # ---------- punto de entrada ----------

    def parsear(self) -> NodoPrograma:
        sentencias: list[Nodo] = []
        while self._actual().tipo != TToken.FIN_DE_ARCHIVO:
            sentencias.append(self._sentencia())
            sentencias.extend(self._pendientes)
            self._pendientes = []
        return NodoPrograma(sentencias=sentencias)


    # ---------- sentencias ----------

    def _sentencia(self) -> Nodo:
        try:
            if self._coincide(TToken.VAR):
                return self._sentencia_var()
            if self._coincide(TToken.FUN):
                return self._sentencia_fun()
            if self._coincide(TToken.RETORNA):
                return self._sentencia_retorna()
            if self._coincide(TToken.PRODUCIR):
                return self._sentencia_producir()
            if (token := self._coincide(TToken.ROMPER)):
                return NodoRomper(linea=token.linea)
            if (token := self._coincide(TToken.CONTINUAR)):
                return NodoContinuar(linea=token.linea)
            if self._coincide(TToken.SI):
                return self._sentencia_si()
            if self._coincide(TToken.ELEGIR):
                return self._sentencia_elegir()
            if self._coincide(TToken.INTENTA):
                return self._sentencia_intenta()
            if self._coincide(TToken.LANZAR):
                return self._sentencia_lanzar()
            if self._coincide(TToken.IMPORTAR):
                return self._sentencia_importar()
            if self._coincide(TToken.CLASE):
                return self._sentencia_clase()
            if self._coincide(TToken.MIENTRAS):
                return self._sentencia_mientras()
            if self._coincide(TToken.PARA):
                return self._sentencia_para()
            if self._coincide(TToken.EXTERNO):
                return self._sentencia_externo()
            if self._coincide(TToken.LLAVE_IZQ):
                return self._bloque()
            if self._actual().tipo == TToken.CORCHETE_IZQ and self._es_patron_desestructuracion():
                return self._sentencia_desestructuracion()
            return self._sentencia_expresion()
        finally:
            # punto y coma opcional al final de cada sentencia
            while self._coincide(TToken.PUNTO_Y_COMA):
                pass

    def _sentencia_var(self) -> Nodo:
        if self._coincide(TToken.CORCHETE_IZQ):
            # variable [a, b] = expr  (desestructuración de una lista)
            nombres: list[str] = []
            while True:
                nombre = self._esperar(TToken.IDENTIFICADOR, "se esperaba un nombre dentro de '[...]'")
                nombres.append(nombre.lexema)
                if not self._coincide(TToken.COMA):
                    break
            cierre = self._esperar(TToken.CORCHETE_DER, "se esperaba ']' tras los nombres")
            self._esperar(TToken.IGUAL, "se esperaba '=' tras 'variable [a, b]' (ej: variable [a, b] = [1, 2])")
            inicializador = self._expresion()
            return NodoDeclaracionLista(nombres=nombres, inicializador=inicializador, linea=cierre.linea)
        token = self._esperar(TToken.IDENTIFICADOR, "se esperaba un nombre de variable")
        tipo = self._tipo_anotado() if self._coincide(TToken.DOSPUNTOS) else None
        inicializador = self._expresion() if self._coincide(TToken.IGUAL) else None
        return NodoDeclaracionVar(nombre=token.lexema, inicializador=inicializador, linea=token.linea, tipo=tipo)

    def _es_patron_desestructuracion(self) -> bool:
        """¿Viene '[a, b] ='? (patrón de nombres seguido de asignación)."""
        i = self.pos + 1
        def tipo(k: int):
            return self.tokens[k].tipo if k < len(self.tokens) else TToken.FIN_DE_ARCHIVO
        if tipo(i) != TToken.IDENTIFICADOR:
            return False
        i += 1
        while tipo(i) == TToken.COMA:
            if tipo(i + 1) != TToken.IDENTIFICADOR:
                return False
            i += 2
        return tipo(i) == TToken.CORCHETE_DER and tipo(i + 1) == TToken.IGUAL

    def _sentencia_desestructuracion(self) -> Nodo:
        inicio = self._avanzar()  # '['
        nombres: list[str] = []
        while True:
            nombres.append(self._esperar(TToken.IDENTIFICADOR, "se esperaba un nombre").lexema)
            if not self._coincide(TToken.COMA):
                break
        self._esperar(TToken.CORCHETE_DER, "se esperaba ']'")
        self._esperar(TToken.IGUAL, "se esperaba '='")
        valor = self._expresion()
        asignacion = NodoAsignacionLista(nombres=nombres, valor=valor, linea=inicio.linea)
        return NodoExpresion(expresion=asignacion, linea=inicio.linea)

    def _sentencia_clase(self) -> Nodo:
        """clase Nombre [hereda Padre] { funcion metodo(...) { ... } ... }"""
        token = self._actual()
        nombre = self._esperar(TToken.IDENTIFICADOR, "se esperaba el nombre de la clase: 'clase Persona { ... }'")
        padre = None
        if self._coincide(TToken.HEREDA):
            padre = self._esperar(TToken.IDENTIFICADOR, "se esperaba la clase madre tras 'hereda'").lexema
        self._esperar(TToken.LLAVE_IZQ, "se esperaba '{' tras el nombre de la clase")
        metodos: list = []
        while self._actual().tipo not in (TToken.LLAVE_DER, TToken.FIN_DE_ARCHIVO):
            while self._coincide(TToken.PUNTO_Y_COMA):
                pass
            if self._actual().tipo == TToken.LLAVE_DER:
                break
            if not self._coincide(TToken.FUN):
                raise self._error(
                    "dentro de una clase solo van métodos: 'funcion nombre(...) { ... }'"
                )
            metodos.append(self._sentencia_fun())
        self._esperar(TToken.LLAVE_DER, "se esperaba '}' para cerrar la clase")
        return NodoClase(nombre=nombre.lexema, metodos=metodos, padre=padre, linea=token.linea)

    def _sentencia_lanzar(self) -> Nodo:
        token = self._actual()
        expresion = self._expresion()
        return NodoLanzar(expresion=expresion, linea=token.linea)

    def _sentencia_importar(self) -> Nodo:
        token = self._actual()
        ruta_token = self._avanzar()
        if ruta_token.tipo != TToken.CADENA:
            raise ErrorSintaxis(
                'importar espera la ruta entre comillas: importar "utilidades.jp"',
                ruta_token.linea, ruta_token.columna,
            )
        alias = None
        if self._actual().tipo == TToken.IDENTIFICADOR and self._actual().lexema == "como":
            self._avanzar()
            alias = self._esperar(TToken.IDENTIFICADOR, "se esperaba un nombre tras 'como'").lexema
        return NodoImportar(ruta=str(ruta_token.literal), alias=alias, linea=token.linea)

    def _sentencia_fun(self) -> Nodo:
        token = self._esperar(TToken.IDENTIFICADOR, "se esperaba el nombre de la función")
        parametros, defectos, tipos = self._parametros("el nombre de la función")
        tipo_retorno = self._tipo_anotado() if self._coincide(TToken.DOSPUNTOS) else None
        self._esperar(TToken.LLAVE_IZQ, "se esperaba '{' antes del cuerpo de la función")
        cuerpo = self._bloque()
        return NodoFuncion(nombre=token.lexema, parametros=parametros, cuerpo=cuerpo, linea=token.linea, defectos=defectos, tipos=tipos, tipo_retorno=tipo_retorno)

    def _tipo_anotado(self) -> str:
        """Lee ': tipo' ya consumido el ':' y valida el nombre del tipo."""
        token = self._esperar(
            TToken.IDENTIFICADOR,
            "se esperaba un tipo: numero, entero, texto, booleano, lista, diccionario, "
            "funcion, nulo, puntero o cualquiera",
        )
        tipo = token.lexema.replace("número", "numero")
        if tipo not in _TIPOS_ANOTABLES:
            raise ErrorSintaxis(
                f"tipo desconocido '{token.lexema}': usa numero, entero, texto, booleano, "
                "lista, diccionario, funcion, nulo, puntero o cualquiera",
                token.linea, token.columna,
            )
        return tipo

    def _parametros(self, tras_que: str) -> tuple[list[str], list, list]:
        """Parámetros, con valores por defecto opcionales: funcion f(a, b = 2).

        Devuelve (nombres, defectos, tipos) alineados; defectos[i] y
        tipos[i] son None si el parámetro i es obligatorio / va sin anotar.
        Tras el primer defecto, todos deben tenerlo.
        """
        self._esperar(TToken.PAREN_IZQ, f"se esperaba '(' tras {tras_que}")
        parametros: list[str] = []
        defectos: list = []
        tipos: list = []
        ya_hay_defecto = False
        if self._actual().tipo != TToken.PAREN_DER:
            while True:
                parametro = self._esperar(TToken.IDENTIFICADOR, "se esperaba un nombre de parámetro")
                tipo = None
                if self._coincide(TToken.DOSPUNTOS):
                    tipo = self._tipo_anotado()
                defecto = None
                if self._coincide(TToken.IGUAL):
                    defecto = self._expresion()
                    ya_hay_defecto = True
                elif ya_hay_defecto:
                    raise ErrorSintaxis(
                        f"el parámetro '{parametro.lexema}' necesita un valor por defecto: "
                        "tras el primer 'parametro = valor', todos deben llevarlo",
                        parametro.linea, parametro.columna,
                    )
                parametros.append(parametro.lexema)
                defectos.append(defecto)
                tipos.append(tipo)
                if not self._coincide(TToken.COMA):
                    break
        self._esperar(TToken.PAREN_DER, "se esperaba ')' tras los parámetros")
        return parametros, defectos, tipos

    def _sentencia_retorna(self) -> Nodo:
        token = self._actual()
        valor = None
        # Si la línea cambió o viene un cierre, no hay valor de retorno
        if token.tipo not in (TToken.PUNTO_Y_COMA, TToken.LLAVE_DER, TToken.FIN_DE_ARCHIVO):
            valor = self._expresion()
        return NodoRetorna(valor=valor, linea=token.linea)

    def _sentencia_producir(self) -> Nodo:
        token = self._actual()
        valor = None
        # Igual que 'retorna': si viene un cierre, no hay valor cedido
        if token.tipo not in (TToken.PUNTO_Y_COMA, TToken.LLAVE_DER, TToken.FIN_DE_ARCHIVO):
            valor = self._expresion()
        return NodoProducir(valor=valor, linea=token.linea)

    def _sentencia_si(self) -> Nodo:
        token = self._actual()
        condicion = self._condicion("si")
        entonces = self._cuerpo_sentencia()
        sino = None
        if self._coincide(TToken.SINO):
            if self._coincide(TToken.SI):
                # 'sino si' → bloque con un solo 'si' anidado
                sino = NodoBloque(sentencias=[self._sentencia_si()])
            else:
                sino = self._cuerpo_sentencia()
        return NodoSi(condicion=condicion, entonces=entonces, sino=sino, linea=token.linea)

    def _condicion(self, palabra: str) -> Nodo:
        """Condición de si/mientras: paréntesis opcionales.

        'si (a > b) {'  y  'si a > b {'  son equivalentes.
        """
        en_parentesis = self._coincide(TToken.PAREN_IZQ)
        condicion = self._expresion()
        if en_parentesis:
            self._esperar(TToken.PAREN_DER, f"se esperaba ')' tras la condición de '{palabra}'")
        return condicion

    def _cuerpo_sentencia(self, que: str = "tras la condición") -> NodoBloque:
        """Cuerpo de si/mientras/para/elegir: '{ varias }' o ': una sola'."""
        if self._coincide(TToken.LLAVE_IZQ):
            return self._bloque()
        if self._coincide(TToken.DOSPUNTOS):
            sentencia = self._sentencia()
            declara = isinstance(sentencia, (NodoDeclaracionVar, NodoDeclaracionLista, NodoImportar, NodoFuncion))
            return NodoBloque(sentencias=[sentencia], declara=declara)
        raise self._error(f"se esperaba '{{' (varias sentencias) o ':' (una sola) {que}")

    def _sentencia_elegir(self) -> Nodo:
        """elegir expr { caso a, b { ... } caso c: ... sino { ... } }

        No hay caída entre casos: se ejecuta UN solo bloque (el primero que
        coincide) y, si ninguno coincide, el 'sino' (opcional).
        """
        token = self._actual()
        expresion = self._expresion()
        self._esperar(TToken.LLAVE_IZQ, "se esperaba '{' tras el valor de 'elegir'")
        casos: list[tuple[list[Nodo], NodoBloque]] = []
        sino: NodoBloque | None = None
        while self._actual().tipo not in (TToken.LLAVE_DER, TToken.FIN_DE_ARCHIVO):
            if self._coincide(TToken.CASO):
                valores = [self._expresion()]
                while self._coincide(TToken.COMA):
                    valores.append(self._expresion())
                cuerpo = self._cuerpo_sentencia("tras 'caso'")
                casos.append((valores, cuerpo))
                continue
            if self._coincide(TToken.SINO):
                sino = self._cuerpo_sentencia("tras 'sino'")
                break  # 'sino' cierra el elegir: solo queda la llave final
            raise self._error("se esperaba 'caso' o 'sino' dentro de 'elegir'")
        self._esperar(TToken.LLAVE_DER, "se esperaba '}' para cerrar el 'elegir'")
        return NodoElegir(expresion=expresion, casos=casos, sino=sino, linea=token.linea)

    def _sentencia_intenta(self) -> Nodo:
        """intenta { ... } atrapa error { ... } finalmente { ... }

        El nombre del error es opcional; solo existe dentro del bloque 'atrapa'.
        'finalmente' es opcional y se ejecuta siempre. Se necesita al menos
        uno de los dos: atrapa o finalmente.
        """
        token = self._actual()
        self._esperar(TToken.LLAVE_IZQ, "se esperaba '{' tras 'intenta'")
        cuerpo = self._bloque()
        nombre_error = None
        captura = None
        if self._coincide(TToken.ATRAPA):
            if self._actual().tipo == TToken.IDENTIFICADOR:
                nombre_error = self._avanzar().lexema
            captura = self._cuerpo_sentencia("tras 'atrapa'")
        finalmente = None
        if self._coincide(TToken.FINALMENTE):
            finalmente = self._cuerpo_sentencia("tras 'finalmente'")
        if captura is None and finalmente is None:
            raise ErrorSintaxis(
                "se esperaba 'atrapa' o 'finalmente' tras el bloque de 'intenta' "
                "(así: intenta { ... } atrapa error { ... })",
                token.linea, token.columna,
            )
        return NodoIntentar(
            cuerpo=cuerpo, nombre_error=nombre_error, captura=captura,
            linea=token.linea, finalmente=finalmente,
        )

    def _sentencia_mientras(self) -> Nodo:
        token = self._actual()
        condicion = self._condicion("mientras")
        cuerpo = self._cuerpo_sentencia()
        return NodoMientras(condicion=condicion, cuerpo=cuerpo, linea=token.linea)

    def _sentencia_para(self) -> Nodo:
        token = self._actual()
        en_parentesis = self._coincide(TToken.PAREN_IZQ)
        variable = self._esperar(TToken.IDENTIFICADOR, "se esperaba la variable: 'para i en ...'")
        variable2 = None
        if self._coincide(TToken.COMA):
            variable2 = self._esperar(
                TToken.IDENTIFICADOR, "se esperaba el segundo nombre: 'para i, valor en ...'"
            ).lexema
        self._esperar(TToken.EN, "se esperaba 'en' (ej: 'para i en 1..10')")
        iterable = self._expresion()
        if en_parentesis:
            self._esperar(TToken.PAREN_DER, "se esperaba ')' tras el 'para'")
        cuerpo = self._cuerpo_sentencia()
        return NodoPara(variable=variable.lexema, iterable=iterable, cuerpo=cuerpo,
                        linea=token.linea, variable2=variable2)

    def _bloque(self) -> NodoBloque:
        sentencias: list[Nodo] = []
        while self._actual().tipo not in (TToken.LLAVE_DER, TToken.FIN_DE_ARCHIVO):
            sentencias.append(self._sentencia())
            sentencias.extend(self._pendientes)
            self._pendientes = []
        self._esperar(TToken.LLAVE_DER, "se esperaba '}' para cerrar el bloque")
        declara = any(isinstance(s, (NodoDeclaracionVar, NodoDeclaracionLista, NodoImportar, NodoFuncion)) for s in sentencias)
        return NodoBloque(sentencias=sentencias, declara=declara)

    def _sentencia_externo(self) -> Nodo:
        """`externo "libz" { funcion f(a: entero) -> entero }`.

        Es azúcar del parser, igual que en motor-c/parser.c: cada función
        declarada se convierte en una función JP normal que reenvía a
        `_externo_llamar` con la firma como texto. No añade nodos ni bytecode.
        """
        biblioteca = self._esperar(
            TToken.CADENA,
            'se esperaba el nombre de la biblioteca entre comillas: externo "libz" { ... }',
        )
        self._esperar(TToken.LLAVE_IZQ, "se esperaba '{' tras el nombre de la biblioteca")
        funciones: list[Nodo] = []
        while self._actual().tipo not in (TToken.LLAVE_DER, TToken.FIN_DE_ARCHIVO):
            while self._coincide(TToken.PUNTO_Y_COMA):
                pass
            if self._actual().tipo == TToken.LLAVE_DER:
                break
            if not self._coincide(TToken.FUN):
                raise self._error(
                    "dentro de 'externo' sólo van funciones: funcion nombre(a: tipo) -> tipo"
                )
            nombre = self._esperar(TToken.IDENTIFICADOR, "se esperaba el nombre de la función externa")
            self._esperar(TToken.PAREN_IZQ, "se esperaba '(' tras el nombre de la función externa")
            parametros: list[str] = []
            tipos: list[str] = []
            if self._actual().tipo != TToken.PAREN_DER:
                while True:
                    parametro = self._esperar(TToken.IDENTIFICADOR, "se esperaba un nombre de parámetro")
                    self._esperar(
                        TToken.DOSPUNTOS,
                        "cada parámetro externo necesita su tipo C: nombre: entero",
                    )
                    tipos.append(self._tipo_anotado())
                    parametros.append(parametro.lexema)
                    if not self._coincide(TToken.COMA):
                        break
            self._esperar(TToken.PAREN_DER, "se esperaba ')' tras los parámetros externos")
            tipo_retorno = None
            if self._coincide(TToken.MENOS):
                self._esperar(TToken.MAYOR, "se esperaba '>' en '-> tipo'")
                tipo_retorno = self._tipo_anotado()
            elif self._coincide(TToken.DOSPUNTOS):
                tipo_retorno = self._tipo_anotado()
            linea = nombre.linea
            argumentos: list[Nodo] = [
                NodoCadena(valor=biblioteca.literal, linea=linea),
                NodoCadena(valor=nombre.lexema, linea=linea),
                NodoCadena(valor=tipo_retorno or "nulo", linea=linea),
                NodoCadena(valor=",".join(tipos), linea=linea),
            ]
            argumentos.extend(NodoVariable(nombre=p, linea=linea) for p in parametros)
            llamada = NodoLlamada(
                callee=NodoVariable(nombre="_externo_llamar", linea=linea),
                argumentos=argumentos,
                linea=linea,
            )
            funciones.append(
                NodoFuncion(
                    nombre=nombre.lexema,
                    parametros=parametros,
                    cuerpo=NodoBloque(
                        sentencias=[NodoRetorna(valor=llamada, linea=linea)], declara=False
                    ),
                    linea=linea,
                    defectos=[None] * len(parametros),
                    tipos=list(tipos),
                )
            )
        self._esperar(TToken.LLAVE_DER, "se esperaba '}' para cerrar el bloque 'externo'")
        if not funciones:
            raise ErrorSintaxis(
                "el bloque 'externo' no declara ninguna función",
                biblioteca.linea,
                biblioteca.columna,
            )
        self._pendientes.extend(funciones[1:])
        return funciones[0]

    def _sentencia_expresion(self) -> Nodo:
        token = self._actual()
        expresion = self._expresion()
        return NodoExpresion(expresion=expresion, linea=token.linea)

    # ---------- expresiones ----------

    def _expresion(self) -> Nodo:
        return self._asignacion()

    def _asignacion(self) -> Nodo:
        expr = self._rango()
        token = self._coincide(
            TToken.IGUAL,
            TToken.MAS_IGUAL,
            TToken.MENOS_IGUAL,
            TToken.POR_IGUAL,
            TToken.ENTRE_IGUAL,
            TToken.MODULO_IGUAL,
        )
        if token is None:
            return expr
        valor = self._asignacion()
        if token.tipo is not TToken.IGUAL:
            # x += 2  se convierte en  x = x + 2 (también con lista[i] y d.clave)
            operador = _OPERADORES_COMPUESTOS[token.tipo]
            valor = NodoBinario(operador=operador, izquierda=expr, derecha=valor, linea=token.linea)
        if isinstance(expr, NodoLista) and expr.elementos and all(
            isinstance(e, NodoVariable) for e in expr.elementos
        ):
            # [a, b] = [b, a]: desestructuración sobre variables ya existentes
            return NodoAsignacionLista(
                nombres=[e.nombre for e in expr.elementos if isinstance(e, NodoVariable)],
                valor=valor, linea=expr.linea,
            )
        if isinstance(expr, NodoVariable):
            return NodoAsignacion(nombre=expr.nombre, valor=valor, linea=expr.linea)
        if isinstance(expr, NodoIndice):
            if expr.seguro:
                raise ErrorSintaxis(
                    "no se puede asignar a un acceso seguro '?.': quita el '?' para asignar",
                    token.linea, token.columna,
                )
            return NodoAsignarIndice(objeto=expr.objeto, indice=expr.indice, valor=valor, linea=expr.linea)
        raise ErrorSintaxis(
            f"el objetivo de {token.lexema!r} debe ser una variable, lista[i] o d.clave",
            token.linea,
            token.columna,
        )

    def _rango(self) -> Nodo:
        """Rango inclusivo '..': 1..10 = del 1 al 10 (5..1 también funciona).

        Admite paso: 1..10 paso 2 -> 1, 3, 5, 7, 9 (también en 'para').
        """
        expr = self._por_defecto()
        if (token := self._coincide(TToken.PUNTO_PUNTO)):
            derecha = self._por_defecto()
            paso = None
            if self._actual().tipo is TToken.IDENTIFICADOR and self._actual().lexema == "paso":
                self._avanzar()
                paso = self._por_defecto()
            return NodoRango(izquierda=expr, derecha=derecha, paso=paso, linea=token.linea)
        return expr

    def _por_defecto(self) -> Nodo:
        """'a ?? b': a si no es nulo; si es nulo, b. Asocia a la derecha:
        a ?? b ?? c es a ?? (b ?? c). La derecha solo se calcula si hace falta."""
        expr = self._o()
        if (token := self._coincide(TToken.DOBLE_INTERROGACION)):
            derecha = self._por_defecto()
            return NodoBinario(operador="??", izquierda=expr, derecha=derecha, linea=token.linea)
        return expr

    def _o(self) -> Nodo:
        expr = self._y()
        while (token := self._coincide(TToken.O)):
            derecha = self._y()
            expr = NodoBinario(operador="o", izquierda=expr, derecha=derecha, linea=token.linea)
        return expr

    def _y(self) -> Nodo:
        expr = self._igualdad()
        while (token := self._coincide(TToken.Y)):
            derecha = self._igualdad()
            expr = NodoBinario(operador="y", izquierda=expr, derecha=derecha, linea=token.linea)
        return expr

    def _igualdad(self) -> Nodo:
        expr = self._comparacion()
        while (token := self._coincide(TToken.IGUAL_IGUAL, TToken.DIFERENTE)):
            derecha = self._comparacion()
            expr = NodoBinario(operador=token.lexema, izquierda=expr, derecha=derecha, linea=token.linea)
        return expr

    def _comparacion(self) -> Nodo:
        expr = self._termino()
        while (token := self._coincide(TToken.MENOR, TToken.MAYOR, TToken.MENOR_IGUAL, TToken.MAYOR_IGUAL)):
            derecha = self._termino()
            expr = NodoBinario(operador=token.lexema, izquierda=expr, derecha=derecha, linea=token.linea)
        return expr

    def _termino(self) -> Nodo:
        expr = self._factor()
        while (token := self._coincide(TToken.MAS, TToken.MENOS)):
            derecha = self._factor()
            expr = _plegar(token.lexema, expr, derecha, token.linea)
        return expr

    def _factor(self) -> Nodo:
        expr = self._unario()
        while (token := self._coincide(TToken.POR, TToken.ENTRE, TToken.MODULO)):
            derecha = self._unario()
            expr = _plegar(token.lexema, expr, derecha, token.linea)
        return expr

    def _unario(self) -> Nodo:
        if (token := self._coincide(TToken.NO, TToken.MENOS)):
            operando = self._unario()
            if token.tipo == TToken.MENOS and isinstance(operando, NodoNumero):
                return NodoNumero(valor=-operando.valor, linea=token.linea)
            return NodoUnario(operador=token.lexema, operando=operando, linea=token.linea)
        if (token := self._coincide(TToken.GENERAR)):
            llamada = self._unario()
            if not isinstance(llamada, NodoLlamada):
                raise self._error("tras 'generar' va una llamada: generar f(...)")
            return NodoGenerar(llamada=llamada, linea=token.linea)
        return self._potencia()

    def _potencia(self) -> Nodo:
        """'**' asocia a la derecha y liga más que el menos unario (como en Python):
        -2 ** 2 = -4  ·  2 ** 3 ** 2 = 512  ·  2 ** -1 = 0.5
        """
        expr = self._llamada()
        if (token := self._coincide(TToken.POTENCIA)):
            derecha = self._unario()  # derecha-asociativa (y admite exponente negativo)
            return _plegar("**", expr, derecha, token.linea)
        return expr

    def _argumentos(self) -> tuple[list[Nodo], int]:
        """Consume '(a, b, ...)': devuelve los argumentos y la línea del ')'."""
        argumentos: list[Nodo] = []
        if self._actual().tipo != TToken.PAREN_DER:
            while True:
                argumentos.append(self._expresion())
                if not self._coincide(TToken.COMA):
                    break
        parentesis = self._esperar(TToken.PAREN_DER, "se esperaba ')' tras los argumentos")
        return argumentos, parentesis.linea

    def _rebanada(self, objeto: Nodo, inicio: Nodo | None = None) -> Nodo:
        """x[a:b] y x[a:b:c] se convierten en rebanada(x, a, b, c).

        Las tres partes son opcionales: x[:3], x[2:], x[::-1]. Lo que falta
        viaja como nulo y la nativa decide el valor por defecto (como Python).
        """
        linea = self._actual().linea
        self._esperar(TToken.DOSPUNTOS, "se esperaba ':' en la rebanada")
        fin = None
        paso = None
        if self._actual().tipo not in (TToken.DOSPUNTOS, TToken.CORCHETE_DER):
            fin = self._expresion()
        if self._coincide(TToken.DOSPUNTOS) and self._actual().tipo != TToken.CORCHETE_DER:
            paso = self._expresion()
        cierre = self._esperar(TToken.CORCHETE_DER, "se esperaba ']' tras la rebanada")
        partes = [inicio, fin, paso]
        argumentos = [objeto, *(parte if parte is not None else NodoNulo(linea=linea) for parte in partes)]
        return NodoLlamada(
            callee=NodoVariable(nombre="rebanada", linea=cierre.linea),
            argumentos=argumentos,
            linea=cierre.linea,
        )

    def _llamada(self) -> Nodo:
        expr = self._primario()
        # '?.' vuelve segura TODA la cadena que sigue (como en JS/TS):
        # a?.b.c() con a nulo da nulo sin evaluar ni .c ni la llamada.
        cadena_segura = False
        while True:
            if self._actual().tipo == TToken.INTERROGACION_PUNTO:
                self._avanzar()
                cadena_segura = True
                if self._coincide(TToken.PAREN_IZQ):
                    argumentos, linea = self._argumentos()
                    expr = NodoLlamada(callee=expr, argumentos=argumentos, linea=linea, seguro=True)
                elif self._coincide(TToken.CORCHETE_IZQ):
                    indice = self._expresion()
                    cierre = self._esperar(TToken.CORCHETE_DER, "se esperaba ']' tras el índice")
                    expr = NodoIndice(objeto=expr, indice=indice, linea=cierre.linea, seguro=True)
                else:
                    clave = self._avanzar()
                    if clave.tipo not in _CLAVES_VALIDAS:
                        raise ErrorSintaxis(
                            "después de '?.' va el nombre de la clave",
                            clave.linea,
                            clave.columna,
                        )
                    expr = NodoIndice(
                        objeto=expr,
                        indice=NodoCadena(valor=clave.lexema, linea=clave.linea),
                        linea=clave.linea,
                        seguro=True,
                    )
            elif self._coincide(TToken.PAREN_IZQ):
                argumentos, linea = self._argumentos()
                expr = NodoLlamada(callee=expr, argumentos=argumentos, linea=linea, seguro=cadena_segura)
            elif (
                self._actual().tipo == TToken.CORCHETE_IZQ
                and self._actual().linea != self.tokens[self.pos - 1].linea
                and self._es_patron_desestructuracion()
            ):
                break  # '[a, b] = ...' en otra línea es la sentencia siguiente, no un índice
            elif self._coincide(TToken.CORCHETE_IZQ):
                if self._actual().tipo == TToken.DOSPUNTOS:
                    expr = self._rebanada(expr)
                else:
                    indice = self._expresion()
                    if self._actual().tipo == TToken.DOSPUNTOS:
                        expr = self._rebanada(expr, indice)
                    else:
                        cierre = self._esperar(TToken.CORCHETE_DER, "se esperaba ']' tras el índice")
                        expr = NodoIndice(
                            objeto=expr, indice=indice, linea=cierre.linea, seguro=cadena_segura
                        )
            elif self._coincide(TToken.PUNTO):
                clave = self._avanzar()
                if clave.tipo not in _CLAVES_VALIDAS:
                    raise ErrorSintaxis(
                        "después de '.' va el nombre de la clave",
                        clave.linea,
                        clave.columna,
                    )
                expr = NodoIndice(
                    objeto=expr,
                    indice=NodoCadena(valor=clave.lexema, linea=clave.linea),
                    linea=clave.linea,
                    seguro=cadena_segura,
                )
            else:
                break
        return expr

    def _primario(self) -> Nodo:
        token = self._avanzar()
        if token.tipo == TToken.CADENA_INI:
            return self._interpolacion(token)
        if token.tipo == TToken.NUMERO:
            return NodoNumero(valor=token.literal, linea=token.linea)
        if token.tipo == TToken.CADENA:
            return NodoCadena(valor=token.literal, linea=token.linea)
        if token.tipo == TToken.VERDADERO:
            return NodoBooleano(valor=True, linea=token.linea)
        if token.tipo == TToken.FALSO:
            return NodoBooleano(valor=False, linea=token.linea)
        if token.tipo == TToken.NULO:
            return NodoNulo(linea=token.linea)
        if token.tipo == TToken.IDENTIFICADOR:
            return NodoVariable(nombre=token.lexema, linea=token.linea)
        if token.tipo == TToken.FUN:
            # Función anónima como valor:  funcion(x) { devuelve x * 2 }
            parametros, defectos, tipos = self._parametros("'funcion'")
            tipo_retorno = self._tipo_anotado() if self._coincide(TToken.DOSPUNTOS) else None
            self._esperar(TToken.LLAVE_IZQ, "se esperaba '{' antes del cuerpo de la función")
            cuerpo = self._bloque()
            return NodoFuncion(nombre="", parametros=parametros, cuerpo=cuerpo, linea=token.linea, defectos=defectos, tipos=tipos, tipo_retorno=tipo_retorno)
        if token.tipo == TToken.CORCHETE_IZQ:
            elementos: list[Nodo] = []
            if self._actual().tipo != TToken.CORCHETE_DER:
                while True:
                    elementos.append(self._expresion())
                    if self._actual().tipo == TToken.PARA:
                        if len(elementos) > 1:
                            raise ErrorSintaxis(
                                "una comprensión lleva una sola expresión antes de 'para'",
                                token.linea,
                                token.columna,
                            )
                        comprension = self._comprension(elementos[0], token.linea)
                        self._esperar(TToken.CORCHETE_DER, "se esperaba ']' tras la comprensión")
                        return comprension
                    if not self._coincide(TToken.COMA):
                        break
            self._esperar(TToken.CORCHETE_DER, "se esperaba ']' tras la lista")
            return NodoLista(elementos=elementos, linea=token.linea)
        if token.tipo == TToken.LLAVE_IZQ:
            pares: list[tuple[Nodo, Nodo]] = []
            if self._actual().tipo != TToken.LLAVE_DER:
                while True:
                    clave_token = self._actual()
                    es_nombre_suelto = clave_token.tipo in _CLAVES_VALIDAS
                    if es_nombre_suelto:
                        self._avanzar()
                        clave = NodoCadena(valor=clave_token.lexema, linea=clave_token.linea)
                    elif clave_token.tipo == TToken.CADENA:
                        self._avanzar()
                        clave = NodoCadena(valor=clave_token.literal, linea=clave_token.linea)
                    else:
                        raise ErrorSintaxis(
                            "las claves de un diccionario son nombres o cadenas, ej: {nombre: \"Ana\"}",
                            clave_token.linea,
                            clave_token.columna,
                        )
                    self._esperar(TToken.DOSPUNTOS, "se esperaba ':' entre la clave y el valor")
                    valor = self._expresion()
                    if self._actual().tipo == TToken.PARA:
                        if pares:
                            raise ErrorSintaxis(
                                "una comprensión lleva un solo par clave: valor antes de 'para'",
                                token.linea,
                                token.columna,
                            )
                        # En una comprensión `{x: x * 2 para x en xs}` un nombre
                        # suelto es la variable, no una clave de texto.
                        if es_nombre_suelto:
                            clave = NodoVariable(nombre=clave_token.lexema, linea=clave_token.linea)
                        par = NodoLista(elementos=[clave, valor], linea=token.linea)
                        par = self._comprension(par, token.linea)
                        self._esperar(TToken.LLAVE_DER, "se esperaba '}' para cerrar el diccionario")
                        return NodoLlamada(
                            callee=NodoVariable(nombre="a_diccionario", linea=token.linea),
                            argumentos=[par],
                            linea=token.linea,
                        )
                    pares.append((clave, valor))
                    if not self._coincide(TToken.COMA):
                        break
            self._esperar(TToken.LLAVE_DER, "se esperaba '}' para cerrar el diccionario")
            return NodoDiccionario(pares=pares, linea=token.linea)
        if token.tipo == TToken.PAREN_IZQ:
            expr = self._expresion()
            self._esperar(TToken.PAREN_DER, "se esperaba ')' tras la expresión")
            return expr
        encontrado = "fin del archivo" if token.tipo == TToken.FIN_DE_ARCHIVO else repr(token.lexema)
        raise ErrorSintaxis(f"se esperaba una expresión, pero se encontró {encontrado}", token.linea, token.columna)

    def _comprension(self, elemento: Nodo, linea: int) -> Nodo:
        """`EXPR para x en ITER si COND` → mapear(filtrar(ITER, funcion(x) {...}),
        funcion(x) { devuelve EXPR }), que ya existe en los dos motores.

        Se queda en el parser: no añade nodos ni bytecode, así que la paridad
        del AST y del bytecode no cambia. Consume hasta el 'si'/']', pero el
        cierre lo come quien llama.
        """
        self._avanzar()  # 'para'
        variable = self._esperar(
            TToken.IDENTIFICADOR, "se esperaba el nombre de la variable en la comprensión"
        )
        self._esperar(TToken.EN, "se esperaba 'en' tras la variable de la comprensión")
        iterable = self._expresion()
        condicion = None
        if self._coincide(TToken.SI):
            condicion = self._expresion()
        if condicion is not None:
            iterable = NodoLlamada(
                callee=NodoVariable(nombre="filtrar", linea=linea),
                argumentos=[iterable, self._funcion_comprension(variable.lexema, condicion, linea)],
                linea=linea,
            )
        return NodoLlamada(
            callee=NodoVariable(nombre="mapear", linea=linea),
            argumentos=[iterable, self._funcion_comprension(variable.lexema, elemento, linea)],
            linea=linea,
        )

    def _funcion_comprension(self, variable: str, valor: Nodo, linea: int) -> NodoFuncion:
        """funcion(x) { devuelve EXPR } con la forma exacta que arma el parser C."""
        return NodoFuncion(
            nombre="",
            parametros=[variable],
            cuerpo=NodoBloque(sentencias=[NodoRetorna(valor=valor, linea=linea)]),
            linea=linea,
            defectos=[None],
            tipos=[None],
        )

    def _interpolacion(self, token: Token) -> Nodo:
        """Convierte CADENA_INI [expr] (CADENA_MEDIO [expr])* CADENA_FIN en
        NodoInterpolacion (partes de texto + expresiones alternadas)."""
        partes: list[Nodo] = [NodoCadena(valor=token.literal, linea=token.linea)]
        while True:
            partes.append(self._expresion())
            token_medio = self._avanzar()
            if token_medio.tipo == TToken.CADENA_FIN:
                partes.append(NodoCadena(valor=token_medio.literal, linea=token_medio.linea))
                break
            if token_medio.tipo != TToken.CADENA_MEDIO:
                raise ErrorSintaxis(
                    "interpolación mal formada: falta el '}'",
                    token_medio.linea,
                    token_medio.columna,
                )
            partes.append(NodoCadena(valor=token_medio.literal, linea=token_medio.linea))
        return NodoInterpolacion(partes=partes, linea=token.linea)


def parsear(tokens: list[Token]) -> NodoPrograma:
    """Función de conveniencia: tokens -> AST."""
    return Parser(tokens).parsear()


def _plegar(operador: str, izq: Nodo, der: Nodo, linea: int) -> Nodo:
    """Plegado de constantes (optimización): 2 + 3 se calcula ya en el parseo."""
    if isinstance(izq, NodoNumero) and isinstance(der, NodoNumero):
        a, b = izq.valor, der.valor
        if operador == "+":
            return NodoNumero(valor=a + b, linea=linea)
        if operador == "-":
            return NodoNumero(valor=a - b, linea=linea)
        if operador == "*":
            return NodoNumero(valor=a * b, linea=linea)
        if operador == "/" and b != 0:
            if isinstance(a, int) and isinstance(b, int) and a % b == 0:
                return NodoNumero(valor=a // b, linea=linea)
            return NodoNumero(valor=a / b, linea=linea)
        if operador == "%" and b != 0:
            return NodoNumero(valor=a % b, linea=linea)
        if operador == "**":
            try:
                return NodoNumero(valor=a**b, linea=linea)
            except (OverflowError, ZeroDivisionError):
                pass  # 0 ** -1: el error se cuenta con precisión en ejecución
    if operador == "+" and isinstance(izq, NodoCadena) and isinstance(der, NodoCadena):
        return NodoCadena(valor=izq.valor + der.valor, linea=linea)
    return NodoBinario(operador=operador, izquierda=izq, derecha=der, linea=linea)
