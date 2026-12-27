//---------------------------------------------------------
// macro.c - syntax-rules macros for SK
//
// (define-syntax name (syntax-rules (literal ...) (pattern template) ...))
//
// A macro use is expanded while it is compiled: the parser reads the use as
// a datum, the first rule whose pattern matches it is chosen, and its
// template, filled in with what the pattern variables matched, is turned
// straight into tokens that the parser compiles in place of the use (see
// TokenReplay). The expansion builds no Scheme objects, so expanding cannot
// trigger a collection.
//
// Patterns support literals, _, nested ellipses (also with patterns after
// them, (a ... b c), and with a dotted tail, (a ... . r)), dotted patterns
// and vector patterns. Templates support ellipses (also several in a row,
// x ... ..., which flatten), (... ...) to produce an ellipsis, and vectors.
// A custom ellipsis can be named: (syntax-rules ::: (literal ...) rule ...).
//
// Hygiene: names a template itself binds (lambda and define formals, let,
// let*, letrec and do variables, named let names) are renamed apart in each
// expansion, so a macro's own temporaries never capture or shadow names in
// the code passed to it. Other names in a template refer to whatever they
// mean where the macro is used.
//
// Copyright (c) 2026 Mark Seminatore
//----------------------------------------------------------

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "macro.h"
#include "lexer.h"

#define MACRO_TABLE_KEY     "<macros>"  // global holding ((name . spec) ...)
#define MAX_EXPANSIONS      100000      // per top-level form, to stop runaway recursion

int isToken(const char* s);

//-----------------------------------------------
// what pattern variables matched
//-----------------------------------------------

// A match at depth 0 is one datum; at depth n > 0, under n ellipses, it is
// a sequence of 'count' matches of depth n - 1.
typedef struct MatchNode
{
    Object* value;
    int count;
    struct MatchNode* items;
} MatchNode;

typedef struct
{
    const char* name;
    int depth;
    MatchNode node;
} Binding;

typedef struct
{
    Binding* items;
    int count;
    int capacity;
} Bindings;

// a name the template binds, and the name it is renamed to
typedef struct
{
    const char* name;
    char renamed[64];
} Rename;

typedef struct
{
    SKState* pSK;
    Object* literals;           // list of literal symbols
    const char* ellipsis;       // "...", another name, or NULL inside (... template)
    Rename* renames;
    int rename_count;
    int rename_capacity;
    TokenReplay* out;
    int out_capacity;
    int failed;                 // an error was reported
} Expander;

//-----------------------------------------------
// small helpers
//-----------------------------------------------
static int is_symbol(Object* obj)
{
    return obj && IS_OBJ(obj) && IS_SYMBOL(obj);
}

static int is_pair(Object* obj)
{
    return obj && IS_OBJ(obj) && IS_PAIR(obj);
}

static int is_vector(Object* obj)
{
    return obj && IS_OBJ(obj) && IS_VECTOR(obj);
}

static const char* symbol_name(Object* sym)
{
    return ((String*)sym)->value;
}

static int symbol_is(Object* obj, const char* name)
{
    return is_symbol(obj) && name && strcmp(symbol_name(obj), name) == 0;
}

static Object* car(Object* p) { return ((Pair*)p)->car; }
static Object* cdr(Object* p) { return ((Pair*)p)->cdr; }

static void* check_alloc(SKState* pSK, void* p)
{
    return vm_check_alloc(&pSK->vm, p);
}

static void macro_error(Expander* ex, const char* fmt, const char* name)
{
    char msg[256];
    snprintf(msg, sizeof(msg), fmt, name ? name : "");
    if (!ex->failed)
        yyerror(ex->pSK, msg);
    ex->failed = 1;
}

static int is_ellipsis(Expander* ex, Object* obj)
{
    return ex->ellipsis && symbol_is(obj, ex->ellipsis);
}

static int is_literal(Expander* ex, Object* sym)
{
    for (Object* l = ex->literals; is_pair(l); l = cdr(l))
        if (car(l) == sym)
            return 1;
    return 0;
}

// the items of a list as an array, with the pairs that hold them and the
// final cdr (nil for a proper list; the object itself if it is no pair)
typedef struct
{
    Object** items;
    Object** cells;
    int count;
    Object* tail;
} Seq;

static void seq_of_list(SKState* pSK, Object* list, Seq* seq)
{
    int n = 0;
    for (Object* p = list; is_pair(p); p = cdr(p))
        n++;

    seq->items = (Object**)check_alloc(pSK, malloc(sizeof(Object*) * (n + 1)));
    seq->cells = (Object**)check_alloc(pSK, malloc(sizeof(Object*) * (n + 1)));
    seq->count = n;

    Object* p = list;
    for (int i = 0; i < n; i++, p = cdr(p))
    {
        seq->cells[i] = p;
        seq->items[i] = car(p);
    }
    seq->tail = p;
}

static void seq_of_vector(SKState* pSK, Object* vec, Seq* seq)
{
    Vector* v = (Vector*)vec;
    seq->items = (Object**)check_alloc(pSK, malloc(sizeof(Object*) * (v->length + 1)));
    seq->cells = NULL;
    seq->count = v->length;
    memcpy(seq->items, v->items, sizeof(Object*) * v->length);
    seq->tail = NULL;
}

static void seq_free(Seq* seq)
{
    free(seq->items);
    free(seq->cells);
}

//-----------------------------------------------
// bindings
//-----------------------------------------------
static void node_free(MatchNode* node)
{
    for (int i = 0; i < node->count; i++)
        node_free(&node->items[i]);
    free(node->items);
}

static void bindings_free(Bindings* b)
{
    for (int i = 0; i < b->count; i++)
        node_free(&b->items[i].node);
    free(b->items);
    b->items = NULL;
    b->count = b->capacity = 0;
}

static void bindings_add(SKState* pSK, Bindings* b, const char* name, int depth, MatchNode node)
{
    if (b->count == b->capacity)
    {
        b->capacity = b->capacity ? b->capacity * 2 : 8;
        b->items = (Binding*)check_alloc(pSK, realloc(b->items, sizeof(Binding) * b->capacity));
    }
    b->items[b->count].name = name;
    b->items[b->count].depth = depth;
    b->items[b->count].node = node;
    b->count++;
}

static Binding* bindings_find(Bindings* b, const char* name)
{
    for (int i = 0; i < b->count; i++)
        if (strcmp(b->items[i].name, name) == 0)
            return &b->items[i];
    return NULL;
}

//-----------------------------------------------
// matching
//-----------------------------------------------
static int match(Expander* ex, Object* pat, Object* form, Bindings* b);

// the pattern variables in pat, with their depth (ellipses around them)
static void pattern_vars(Expander* ex, Object* pat, int depth, Bindings* vars)
{
    if (is_symbol(pat))
    {
        if (!is_ellipsis(ex, pat) && !symbol_is(pat, "_") && !is_literal(ex, pat))
        {
            MatchNode none = { NULL, 0, NULL };
            bindings_add(ex->pSK, vars, symbol_name(pat), depth, none);
        }
        return;
    }

    Seq seq;
    if (is_pair(pat))
        seq_of_list(ex->pSK, pat, &seq);
    else if (is_vector(pat))
        seq_of_vector(ex->pSK, pat, &seq);
    else
        return;

    for (int i = 0; i < seq.count; i++)
    {
        int under = (i + 1 < seq.count && is_ellipsis(ex, seq.items[i + 1]));
        if (!is_ellipsis(ex, seq.items[i]))
            pattern_vars(ex, seq.items[i], depth + under, vars);
    }
    if (seq.tail)
        pattern_vars(ex, seq.tail, depth, vars);
    seq_free(&seq);
}

// match 'count' forms against pat, which an ellipsis follows: each pattern
// variable of pat is bound to the sequence of what it matched in each
static int match_ellipsis(Expander* ex, Object* pat, Object** forms, int count, Bindings* b)
{
    Bindings vars = { NULL, 0, 0 };
    pattern_vars(ex, pat, 0, &vars);

    Bindings* each = (Bindings*)check_alloc(ex->pSK, calloc(count + 1, sizeof(Bindings)));
    int ok = 1;
    for (int i = 0; i < count && ok; i++)
        ok = match(ex, pat, forms[i], &each[i]);

    if (ok)
    {
        for (int v = 0; v < vars.count; v++)
        {
            MatchNode node = { NULL, count, NULL };
            node.items = (MatchNode*)check_alloc(ex->pSK, calloc(count + 1, sizeof(MatchNode)));
            for (int i = 0; i < count; i++)
            {
                Binding* got = bindings_find(&each[i], vars.items[v].name);
                if (got)
                {
                    node.items[i] = got->node;
                    got->node.items = NULL;     // moved
                    got->node.count = 0;
                }
            }
            bindings_add(ex->pSK, b, vars.items[v].name, vars.items[v].depth + 1, node);
        }
    }

    for (int i = 0; i < count; i++)
        bindings_free(&each[i]);
    free(each);
    free(vars.items);
    return ok;
}

// match a sequence of forms (a list's or a vector's items) against a
// sequence of patterns, at most one of which an ellipsis follows
static int match_seq(Expander* ex, Seq* pat, Seq* form, Bindings* b)
{
    int e = -1;
    for (int i = 0; i + 1 < pat->count; i++)
    {
        if (is_ellipsis(ex, pat->items[i + 1]))
        {
            if (e >= 0)
            {
                macro_error(ex, "syntax-rules: more than one ellipsis in a pattern list%s", NULL);
                return 0;
            }
            e = i;
        }
    }

    if (e < 0)
    {
        if (form->count < pat->count)
            return 0;
        for (int i = 0; i < pat->count; i++)
            if (!match(ex, pat->items[i], form->items[i], b))
                return 0;

        // what is left of the form, against the pattern's tail
        if (form->count == pat->count)
            return match(ex, pat->tail, form->tail, b);
        if (!pat->tail || !form->cells)
            return 0;
        return match(ex, pat->tail, form->cells[pat->count], b);
    }

    int after = pat->count - e - 2;         // patterns after the ellipsis
    int repeat = form->count - e - after;   // forms the ellipsis matches
    if (repeat < 0)
        return 0;

    for (int i = 0; i < e; i++)
        if (!match(ex, pat->items[i], form->items[i], b))
            return 0;
    if (!match_ellipsis(ex, pat->items[e], form->items + e, repeat, b))
        return 0;
    for (int i = 0; i < after; i++)
        if (!match(ex, pat->items[e + 2 + i], form->items[e + repeat + i], b))
            return 0;
    return match(ex, pat->tail, form->tail, b);
}

static int datum_equal(Object* a, Object* b)
{
    if (a == b)
        return 1;
    if (!a || !b)
        return 0;
    if (IS_FLOAT(a) && IS_FLOAT(b))
        return AS_DOUBLE(a) == AS_DOUBLE(b);
    if (IS_OBJ(a) && IS_OBJ(b) && IS_STRING(a) && IS_STRING(b))
        return strcmp(((String*)a)->value, ((String*)b)->value) == 0;
    return 0;
}

static int match(Expander* ex, Object* pat, Object* form, Bindings* b)
{
    if (ex->failed)
        return 0;

    if (is_symbol(pat))
    {
        if (symbol_is(pat, "_"))
            return 1;
        if (is_literal(ex, pat))
            return form == pat;
        MatchNode node = { form, 0, NULL };
        bindings_add(ex->pSK, b, symbol_name(pat), 0, node);
        return 1;
    }

    if (is_pair(pat))
    {
        if (form && !is_pair(form))
            return 0;
        Seq ps, fs;
        seq_of_list(ex->pSK, pat, &ps);
        seq_of_list(ex->pSK, form, &fs);
        int ok = match_seq(ex, &ps, &fs, b);
        seq_free(&ps);
        seq_free(&fs);
        return ok;
    }

    if (is_vector(pat))
    {
        if (!is_vector(form))
            return 0;
        Seq ps, fs;
        seq_of_vector(ex->pSK, pat, &ps);
        seq_of_vector(ex->pSK, form, &fs);
        int ok = match_seq(ex, &ps, &fs, b);
        seq_free(&ps);
        seq_free(&fs);
        return ok;
    }

    return datum_equal(pat, form);
}

//-----------------------------------------------
// renaming the names a template binds
//-----------------------------------------------
static void add_rename(Expander* ex, Object* sym, Bindings* b)
{
    if (!is_symbol(sym) || is_ellipsis(ex, sym) || symbol_is(sym, "_"))
        return;

    const char* name = symbol_name(sym);
    if (bindings_find(b, name))
        return;     // a pattern variable: a name from the use, not the template
    for (int i = 0; i < ex->rename_count; i++)
        if (strcmp(ex->renames[i].name, name) == 0)
            return;

    if (ex->rename_count == ex->rename_capacity)
    {
        ex->rename_capacity = ex->rename_capacity ? ex->rename_capacity * 2 : 8;
        ex->renames = (Rename*)check_alloc(ex->pSK, realloc(ex->renames, sizeof(Rename) * ex->rename_capacity));
    }
    Rename* r = &ex->renames[ex->rename_count++];
    r->name = name;
    snprintf(r->renamed, sizeof(r->renamed), "%.40s%%%d", name, ++ex->pSK->macro_gensym);
}

// add each symbol of a formals list, (a b . c), or a lone symbol
static void add_formals(Expander* ex, Object* formals, Bindings* b)
{
    for (; is_pair(formals); formals = cdr(formals))
        add_rename(ex, car(formals), b);
    add_rename(ex, formals, b);
}

// add the variable of each binding in ((var init) ...)
static void add_binding_vars(Expander* ex, Object* bindings, Bindings* b)
{
    for (; is_pair(bindings); bindings = cdr(bindings))
    {
        Object* binding = car(bindings);
        if (is_pair(binding))
            add_rename(ex, car(binding), b);
    }
}

static void collect_renames(Expander* ex, Object* tmpl, Bindings* b)
{
    if (is_vector(tmpl))
    {
        Vector* v = (Vector*)tmpl;
        for (int i = 0; i < v->length; i++)
            collect_renames(ex, v->items[i], b);
        return;
    }
    if (!is_pair(tmpl))
        return;

    Object* head = car(tmpl);
    Object* rest = cdr(tmpl);
    if (is_symbol(head) && is_pair(rest))
    {
        const char* h = symbol_name(head);
        Object* second = car(rest);
        if (!strcmp(h, "lambda"))
            add_formals(ex, second, b);
        else if (!strcmp(h, "define") && is_pair(second))
            add_formals(ex, cdr(second), b);   // the formals, not the name
        else if (!strcmp(h, "let") && is_symbol(second) && is_pair(cdr(rest)))
        {
            add_rename(ex, second, b);         // named let
            add_binding_vars(ex, car(cdr(rest)), b);
        }
        else if (!strcmp(h, "let") || !strcmp(h, "let*") || !strcmp(h, "letrec") || !strcmp(h, "do"))
            add_binding_vars(ex, second, b);
    }

    for (Object* p = tmpl; is_pair(p); p = cdr(p))
        collect_renames(ex, car(p), b);
}

static const char* renamed(Expander* ex, const char* name)
{
    for (int i = 0; i < ex->rename_count; i++)
        if (strcmp(ex->renames[i].name, name) == 0)
            return ex->renames[i].renamed;
    return NULL;
}

//-----------------------------------------------
// emitting tokens
//-----------------------------------------------
static YYLVAL* emit_token(Expander* ex, int token)
{
    TokenReplay* out = ex->out;
    if (out->count == ex->out_capacity)
    {
        ex->out_capacity = ex->out_capacity ? ex->out_capacity * 2 : 64;
        out->tokens = (int*)check_alloc(ex->pSK, realloc(out->tokens, sizeof(int) * ex->out_capacity));
        out->values = (YYLVAL*)check_alloc(ex->pSK, realloc(out->values, sizeof(YYLVAL) * ex->out_capacity));
    }
    out->tokens[out->count] = token;
    YYLVAL* v = &out->values[out->count++];
    memset(v, 0, sizeof(YYLVAL));
    return v;
}

static void emit_word(Expander* ex, int token, const char* word)
{
    YYLVAL* v = emit_token(ex, token);
    strncpy(v->word, word, BUF_SIZE - 1);
}

// a symbol, as the lexer would return it: an operator, a keyword or an ID
static void emit_symbol(Expander* ex, const char* name)
{
    int token;
    if (name[0] && !name[1] && strchr("+-*/<>=", name[0]))
        token = name[0];
    else
    {
        token = isToken(name);
        if (!token)
            token = ID;
    }
    emit_word(ex, token, name);
}

// a datum from the macro use, as tokens
static void emit_datum(Expander* ex, Object* obj)
{
    if (ex->failed)
        return;

    if (obj == NULL)
        emit_word(ex, NIL, "()");
    else if (IS_TRUE(obj))
        emit_word(ex, TOKEN_TRUE, "#t");
    else if (IS_FALSE(obj))
        emit_word(ex, TOKEN_FALSE, "#f");
    else if (IS_NUM(obj))
        emit_token(ex, NUMBER)->ival = AS_NUM(obj);
    else if (IS_FLOAT(obj))
        emit_token(ex, FLOAT)->fval = (float)AS_DOUBLE(obj);
    else if (IS_CHAR(obj))
        emit_token(ex, CHAR)->ival = (unsigned char)AS_CHAR(obj);
    else if (is_symbol(obj))
        emit_symbol(ex, symbol_name(obj));
    else if (IS_OBJ(obj) && IS_STRING(obj))
        emit_word(ex, STRING, ((String*)obj)->value);
    else if (is_pair(obj))
    {
        emit_word(ex, '(', "(");
        for (; is_pair(obj); obj = cdr(obj))
            emit_datum(ex, car(obj));
        if (obj)
        {
            emit_word(ex, '.', ".");
            emit_datum(ex, obj);
        }
        emit_word(ex, ')', ")");
    }
    else if (is_vector(obj))
    {
        Vector* v = (Vector*)obj;
        emit_word(ex, VECTOR_OPEN, "#(");
        for (int i = 0; i < v->length; i++)
            emit_datum(ex, v->items[i]);
        emit_word(ex, ')', ")");
    }
    else
        macro_error(ex, "syntax-rules: a macro expansion contains a value with no source form%s", NULL);
}

static void emit_template(Expander* ex, Object* tmpl, Bindings* b);

// the pattern variables in tmpl that are bound under at least one ellipsis
static void template_vars(Expander* ex, Object* tmpl, Bindings* b, Bindings* vars)
{
    if (is_symbol(tmpl))
    {
        Binding* got = bindings_find(b, symbol_name(tmpl));
        if (got && got->depth > 0 && !bindings_find(vars, got->name))
            bindings_add(ex->pSK, vars, got->name, got->depth, got->node);
    }
    else if (is_pair(tmpl))
    {
        for (; is_pair(tmpl); tmpl = cdr(tmpl))
            template_vars(ex, car(tmpl), b, vars);
        template_vars(ex, tmpl, b, vars);
    }
    else if (is_vector(tmpl))
    {
        Vector* v = (Vector*)tmpl;
        for (int i = 0; i < v->length; i++)
            template_vars(ex, v->items[i], b, vars);
    }
}

// tmpl followed by 'levels' ellipses: once for each match of the pattern
// variables under ellipses in it, which all must have matched as often
static void emit_ellipsis(Expander* ex, Object* tmpl, Bindings* b, int levels)
{
    Bindings vars = { NULL, 0, 0 };
    template_vars(ex, tmpl, b, &vars);
    if (vars.count == 0)
    {
        macro_error(ex, "syntax-rules: no pattern variable under an ellipsis in a template%s", NULL);
        free(vars.items);
        return;
    }

    int count = vars.items[0].node.count;
    for (int v = 1; v < vars.count; v++)
    {
        if (vars.items[v].node.count != count)
        {
            macro_error(ex, "syntax-rules: pattern variables under one ellipsis matched different counts, e.g. '%s'",
                        vars.items[v].name);
            free(vars.items);
            return;
        }
    }

    // b, with each of those variables bound to its i'th match
    Bindings each = { NULL, 0, 0 };
    each.capacity = b->count;
    each.count = b->count;
    each.items = (Binding*)check_alloc(ex->pSK, malloc(sizeof(Binding) * (b->count + 1)));

    for (int i = 0; i < count && !ex->failed; i++)
    {
        memcpy(each.items, b->items, sizeof(Binding) * b->count);
        for (int v = 0; v < vars.count; v++)
        {
            Binding* got = bindings_find(&each, vars.items[v].name);
            got->node = vars.items[v].node.items[i];
            got->depth = vars.items[v].depth - 1;
        }

        if (levels > 1)
            emit_ellipsis(ex, tmpl, &each, levels - 1);
        else
            emit_template(ex, tmpl, &each);
    }

    free(each.items);       // the nodes belong to b
    free(vars.items);
}

// the elements of a template list or vector, with their ellipses
static void emit_template_seq(Expander* ex, Seq* seq, Bindings* b)
{
    for (int i = 0; i < seq->count && !ex->failed; i++)
    {
        int levels = 0;
        while (i + 1 + levels < seq->count && is_ellipsis(ex, seq->items[i + 1 + levels]))
            levels++;

        if (is_ellipsis(ex, seq->items[i]))
            macro_error(ex, "syntax-rules: misplaced ellipsis in a template%s", NULL);
        else if (levels)
            emit_ellipsis(ex, seq->items[i], b, levels);
        else
            emit_template(ex, seq->items[i], b);
        i += levels;
    }

    if (seq->tail)
    {
        emit_word(ex, '.', ".");
        emit_template(ex, seq->tail, b);
    }
}

static void emit_template(Expander* ex, Object* tmpl, Bindings* b)
{
    if (ex->failed)
        return;

    if (is_symbol(tmpl))
    {
        const char* name = symbol_name(tmpl);
        Binding* got = bindings_find(b, name);
        if (got)
        {
            if (got->depth > 0)
                macro_error(ex, "syntax-rules: pattern variable '%s' used without an ellipsis", name);
            else
                emit_datum(ex, got->node.value);
            return;
        }

        const char* new_name = renamed(ex, name);
        if (new_name)
            emit_word(ex, ID, new_name);
        else
            emit_symbol(ex, name);
        return;
    }

    if (is_pair(tmpl))
    {
        // (... template): template, with its ellipses as plain symbols
        if (is_ellipsis(ex, car(tmpl)) && is_pair(cdr(tmpl)))
        {
            const char* saved = ex->ellipsis;
            ex->ellipsis = NULL;
            emit_template(ex, car(cdr(tmpl)), b);
            ex->ellipsis = saved;
            return;
        }

        Seq seq;
        seq_of_list(ex->pSK, tmpl, &seq);
        emit_word(ex, '(', "(");
        emit_template_seq(ex, &seq, b);
        emit_word(ex, ')', ")");
        seq_free(&seq);
        return;
    }

    if (is_vector(tmpl))
    {
        Seq seq;
        seq_of_vector(ex->pSK, tmpl, &seq);
        emit_word(ex, VECTOR_OPEN, "#(");
        emit_template_seq(ex, &seq, b);
        emit_word(ex, ')', ")");
        seq_free(&seq);
        return;
    }

    emit_datum(ex, tmpl);
}

//-----------------------------------------------
// the macro table
//-----------------------------------------------
static Object* macro_table_key(SKState* pSK)
{
    return vm_new_string(&pSK->vm, MACRO_TABLE_KEY);
}

Object* sk_macro_lookup(SKState* pSK, const char* name)
{
    if (!pSK->macro_count)
        return NULL;

    Object* table = vm_get_global(&pSK->vm, macro_table_key(pSK));
    for (; is_pair(table); table = cdr(table))
    {
        Object* entry = car(table);
        if (is_pair(entry) && symbol_is(car(entry), name))
            return cdr(entry);
    }
    return NULL;
}

// read the rest of a list form, through its ')', onto the stack after
// whatever the caller pushed; returns how many data were read
static int read_rest(SKState* pSK)
{
    int count = 0;
    int t;
    while ((t = yylex(pSK)) != ')' && t != DONE)
    {
        if (t == '.')
        {
            yyerror(pSK, "unexpected '.' in a macro use or definition");
            continue;
        }
        vm_push(&pSK->vm, sk_read_datum(pSK, t));
        count++;
    }
    if (t == DONE)
        yyerror(pSK, "unexpected end of input: missing ')'");
    return count;
}

// a (syntax-rules ...) spec: its ellipsis name, literals and rules
static int parse_spec(SKState* pSK, Object* spec, const char** ellipsis, Object** literals, Object** rules)
{
    if (!is_pair(spec) || !symbol_is(car(spec), "syntax-rules") || !is_pair(cdr(spec)))
        return 0;

    Object* rest = cdr(spec);
    *ellipsis = "...";
    if (is_symbol(car(rest)))
    {
        // (syntax-rules ellipsis (literal ...) rule ...)
        *ellipsis = symbol_name(car(rest));
        rest = cdr(rest);
        if (!is_pair(rest))
            return 0;
    }

    *literals = car(rest);
    for (Object* l = *literals; l; l = cdr(l))
        if (!is_pair(l) || !is_symbol(car(l)))
            return 0;

    *rules = cdr(rest);
    for (Object* r = *rules; r; r = cdr(r))
    {
        if (!is_pair(r))
            return 0;
        Object* rule = car(r);
        // (pattern template), the pattern a list starting with the keyword
        if (!is_pair(rule) || !is_pair(cdr(rule)) || cdr(cdr(rule)) || !is_pair(car(rule)))
            return 0;
    }
    (void)pSK;
    return 1;
}

void sk_define_syntax(SKState* pSK)
{
    int sp = pSK->vm.sp;
    int count = read_rest(pSK);
    Object* name = count >= 1 ? vm_peek(&pSK->vm, count - 1) : NULL;
    Object* spec = count >= 2 ? vm_peek(&pSK->vm, count - 2) : NULL;

    const char* ellipsis;
    Object *literals, *rules;
    if (count != 2 || !is_symbol(name))
        yyerror(pSK, "define-syntax expects a name and a (syntax-rules ...) spec");
    else if (!parse_spec(pSK, spec, &ellipsis, &literals, &rules))
        yyerror(pSK, "define-syntax: malformed (syntax-rules (literal ...) (pattern template) ...)");
    else
    {
        // push (name . spec) onto the table
        Object* key = macro_table_key(pSK);
        vm_push(&pSK->vm, key);
        vm_push(&pSK->vm, name);
        vm_build_list(&pSK->vm, 1, spec);           // (name . spec); spec is still rooted below
        vm_build_list(&pSK->vm, 1, vm_get_global(&pSK->vm, key));
        vm_define_global(&pSK->vm, key, vm_peek(&pSK->vm, 0));
        pSK->macro_count++;
    }

    pSK->vm.sp = sp;
}

TokenReplay* sk_macro_expand(SKState* pSK, Object* spec)
{
    int sp = pSK->vm.sp;
    const char* keyword_name = pSK->yylval.word;

    // the use, as a list, rooted on the stack while it is matched
    vm_push(&pSK->vm, spec);
    vm_push(&pSK->vm, vm_new_symbol(&pSK->vm, keyword_name));
    int count = read_rest(pSK);
    vm_build_list(&pSK->vm, count + 1, NULL);
    Object* form = vm_peek(&pSK->vm, 0);
    const char* name = symbol_name(car(form));

    Expander ex;
    memset(&ex, 0, sizeof(ex));
    ex.pSK = pSK;
    ex.out = (TokenReplay*)check_alloc(pSK, calloc(1, sizeof(TokenReplay)));

    Object* rules = NULL;
    parse_spec(pSK, spec, &ex.ellipsis, &ex.literals, &rules);

    if (++pSK->macro_expansions > MAX_EXPANSIONS)
        macro_error(&ex, "macro '%s' expanded too many times (does it recurse forever?)", name);

    int matched = 0;
    for (; is_pair(rules) && !ex.failed && !matched; rules = cdr(rules))
    {
        Object* rule = car(rules);
        Object* pattern = car(rule);
        Object* tmpl = car(cdr(rule));

        Bindings b = { NULL, 0, 0 };
        // the keyword position matches anything: compare what follows it
        if (match(&ex, cdr(pattern), cdr(form), &b))
        {
            matched = 1;
            collect_renames(&ex, tmpl, &b);
            emit_template(&ex, tmpl, &b);
        }
        bindings_free(&b);
    }

    if (!matched && !ex.failed)
        macro_error(&ex, "no syntax-rules pattern of macro '%s' matches this use", name);

    TokenReplay* out = ex.out;
    if (ex.failed || out->count == 0)
        out->count = 0;

    // continue the form after its '(': drop the expansion's own '(', or
    // make it (begin datum)
    if (out->count > 0 && out->tokens[0] == '(')
    {
        memmove(out->tokens, out->tokens + 1, sizeof(int) * (out->count - 1));
        memmove(out->values, out->values + 1, sizeof(YYLVAL) * (out->count - 1));
        out->count--;
    }
    else
    {
        if (out->count == 0)
            emit_word(&ex, QUOTE, "quote");     // after an error: compile 'name
        else
        {
            emit_word(&ex, ')', ")");           // grow to make room
            memmove(out->tokens + 1, out->tokens, sizeof(int) * (out->count - 1));
            memmove(out->values + 1, out->values, sizeof(YYLVAL) * (out->count - 1));
            out->tokens[0] = BEGIN;
            memset(&out->values[0], 0, sizeof(YYLVAL));
            strcpy(out->values[0].word, "begin");
        }
        if (out->tokens[0] == QUOTE)
            emit_symbol(&ex, name);
        emit_word(&ex, ')', ")");
    }

    free(ex.renames);
    pSK->vm.sp = sp;
    return out;
}
