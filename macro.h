//---------------------------------------------------------
// macro.h - syntax-rules macros for SK
//
// Copyright (c) 2026 Mark Seminatore
//----------------------------------------------------------

#ifndef __MACRO_H
#define __MACRO_H

#include "sk.h"

// The parser expands a macro use at compile time: it reads the use as a
// datum, matches it against the macro's syntax-rules, and hands the
// expansion back to the parser as tokens to compile in its place.

// (define-syntax name (syntax-rules ...)), after its keyword: reads the
// rest of the form, through its ')', and records the macro
void sk_define_syntax(SKState* pSK);

// The macro's syntax-rules spec if 'name' names a macro, else NULL
Object* sk_macro_lookup(SKState* pSK, const char* name);

// Expand a macro use, whose '(' was matched and whose keyword is the
// lookahead: reads the rest of the use, through its ')', and returns the
// tokens to compile in its place. They continue the form after its '(':
// (head args... ) when the expansion is a list, else (begin datum ).
TokenReplay* sk_macro_expand(SKState* pSK, Object* spec);

// read one datum from the lexer; tok is the already-read token (builtins.c)
Object* sk_read_datum(SKState* pSK, int tok);

#endif // __MACRO_H
