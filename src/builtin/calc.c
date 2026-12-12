/* calc - arithmetic expression evaluator (builtin-mcp).

   one string argument, a math expression: numbers (int or float, also
   1e3 style exponents), the + - * / operators, parentheses, and the
   functions pow, nth_root, sin, asin, cos, acos, tan, atan, ln, log
   (ln is natural, log is base 10). '^' is accepted as the power
   operator, right-associative: 2^3^2 = 2^(3^2) = 512.

   a recursive-descent parser over the expression string, no
   allocation, doubles throughout. the grammar:

       expr    := term (('+' | '-') term)*
       term    := unary (('*' | '/') unary)*
       unary   := ('+' | '-') unary | power
       power   := primary ('^' unary)?
       primary := number | name '(' expr (',' expr)? ')' | '(' expr ')'

   errors carry the 0-based position of the offending character so the
   caller can point at it: "calc: unknown function 'sinc' at 9".
   division by zero and domain errors (asin(2), ln(-1), even root of
   a negative) are errors, not inf/nan: the tool answers with a number
   or an error, never a value the model has to interpret. */

#include "builtin/internal.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    const char *s;
    size_t i;
    const char *err; /* sticky error (static text or c->msg) */
    char msg[96];    /* formatted messages (unknown name, bad char) */
    int depth;       /* parser nesting: '(' and function arguments */
} calc_t;

/* nesting cap: every '(' and function call recurses, an unbounded
   chain ("(((...1...)))" x 50000) overflows the stack and takes the
   server down. 200 is far past any real expression */
#define BM_CALC_DEPTH 200

static double calc_expr(calc_t *c);

/* true when one more nesting level fits, else the sticky error is
   set (every caller checks c->err right after entering a level) */
static bool calc_enter(calc_t *c) {
    if (c->depth >= BM_CALC_DEPTH) {
        c->err = "expression nested too deeply";
        return false;
    }
    c->depth++;
    return true;
}

static bool calc_is_name_char(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
           ch == '_';
}

static void calc_skip_ws(calc_t *c) {
    while (c->s[c->i] == ' ' || c->s[c->i] == '\t' ||
           c->s[c->i] == '\n' || c->s[c->i] == '\r')
        c->i++;
}

/* the one- and two-argument functions; NULL name = unknown */
static bool calc_call(const char *name, bool two, double a, double b,
                      double *r, const char **err) {
    bool want_two = !strcmp(name, "pow") || !strcmp(name, "nth_root");
    if (want_two != two) {
        *err = want_two ? "needs 2 arguments" : "takes 1 argument";
        return false;
    }
    if (!strcmp(name, "pow")) {
        *r = pow(a, b);
    } else if (!strcmp(name, "nth_root")) {
        if (a < 0) {
            /* negative base: odd integer n only (-8, 3) -> -2 */
            double rn = rint(b);
            if (b != rn || fmod(rn, 2.0) == 0) {
                *err = "negative base needs an odd integer n";
                return false;
            }
            *r = -pow(-a, 1.0 / b);
        } else {
            if (b == 0) {
                *err = "n must not be 0";
                return false;
            }
            *r = pow(a, 1.0 / b);
        }
        /* pow(x, 1/n) is off by an ulp for perfect roots
           (27^(1/3) = 3.0000000000000004): snap to the exact value
           when r^n reproduces a to the last bit */
        double rn = rint(*r);
        if (rn != 0 && fabs(*r - rn) <= 4 * fabs(*r) * DBL_EPSILON &&
            pow(rn, b) == a)
            *r = rn;
    } else if (!strcmp(name, "sin")) {
        *r = sin(a);
    } else if (!strcmp(name, "asin")) {
        if (a < -1 || a > 1) {
            *err = "argument out of [-1, 1]";
            return false;
        }
        *r = asin(a);
    } else if (!strcmp(name, "cos")) {
        *r = cos(a);
    } else if (!strcmp(name, "acos")) {
        if (a < -1 || a > 1) {
            *err = "argument out of [-1, 1]";
            return false;
        }
        *r = acos(a);
    } else if (!strcmp(name, "tan")) {
        *r = tan(a);
    } else if (!strcmp(name, "atan")) {
        *r = atan(a);
    } else if (!strcmp(name, "ln")) {
        if (a <= 0) {
            *err = "argument must be positive";
            return false;
        }
        *r = log(a);
    } else if (!strcmp(name, "log")) {
        if (a <= 0) {
            *err = "argument must be positive";
            return false;
        }
        *r = log10(a);
    } else {
        return false;
    }
    if (!isfinite(*r)) {
        *err = "result is not finite";
        return false;
    }
    return true;
}

static double calc_primary(calc_t *c) {
    calc_skip_ws(c);
    char ch = c->s[c->i];

    /* number: strtod also takes 1e3, .5, 5. - inf/nan are not
       reachable here (the first char is a digit or a dot) */
    if ((ch >= '0' && ch <= '9') || ch == '.') {
        char *end;
        double v = strtod(c->s + c->i, &end);
        c->i = (size_t)(end - c->s);
        if (!isfinite(v)) {
            c->err = "number out of range";
            return 0;
        }
        return v;
    }

    /* function call: name '(' expr (',' expr)? ')' - the comma is
       seen before the second expr, so the arity is known */
    if ((ch >= 'a' && ch <= 'z') || ch == '_') {
        if (!calc_enter(c)) return 0;
        size_t start = c->i;
        while (calc_is_name_char(c->s[c->i])) c->i++;
        char name[24];
        size_t n = c->i - start;
        if (n < sizeof name) {
            memcpy(name, c->s + start, n);
            name[n] = '\0';
        } else {
            name[0] = '\0'; /* too long: reported as unknown below */
        }
        calc_skip_ws(c);
        if (c->s[c->i] != '(') {
            snprintf(c->msg, sizeof c->msg, "expected '(' after '%.16s'",
                     name);
            c->err = c->msg;
            return 0;
        }
        c->i++; /* '(' */
        double a = calc_expr(c);
        if (c->err) { c->depth--; return 0; }
        double b = 0;
        bool two = false;
        calc_skip_ws(c);
        if (c->s[c->i] == ',') {
            two = true;
            c->i++;
            b = calc_expr(c);
            if (c->err) { c->depth--; return 0; }
            calc_skip_ws(c);
        }
        if (c->s[c->i] != ')') {
            c->err = "expected ')'";
            c->depth--;
            return 0;
        }
        c->i++;
        double r;
        const char *err = NULL;
        if (!calc_call(name, two, a, b, &r, &err)) {
            if (err) {
                snprintf(c->msg, sizeof c->msg, "%s: %s", name, err);
                c->err = c->msg;
            } else {
                snprintf(c->msg, sizeof c->msg, "unknown function '%.16s'",
                         name);
                c->err = c->msg;
            }
            c->depth--;
            return 0;
        }
        c->depth--;
        return r;
    }

    /* parenthesized expression */
    if (ch == '(') {
        if (!calc_enter(c)) return 0;
        c->i++;
        double v = calc_expr(c);
        c->depth--;
        if (c->err) return 0;
        calc_skip_ws(c);
        if (c->s[c->i] != ')') {
            c->err = "expected ')'";
            return 0;
        }
        c->i++;
        return v;
    }

    if (ch == '\0')
        snprintf(c->msg, sizeof c->msg, "unexpected end of expression");
    else
        snprintf(c->msg, sizeof c->msg, "unexpected character '%c'", ch);
    c->err = c->msg;
    return 0;
}

static double calc_unary(calc_t *c);

static double calc_power(calc_t *c) {
    double base = calc_primary(c);
    if (c->err) return 0;
    calc_skip_ws(c);
    if (c->s[c->i] != '^') return base;
    c->i++;
    double e = calc_unary(c);
    if (c->err) return 0;
    double r = pow(base, e);
    if (!isfinite(r)) {
        c->err = "result is not finite";
        return 0;
    }
    return r;
}

static double calc_unary(calc_t *c) {
    calc_skip_ws(c);
    if (c->s[c->i] == '-') {
        c->i++;
        return -calc_unary(c);
    }
    if (c->s[c->i] == '+') {
        c->i++;
        return calc_unary(c);
    }
    return calc_power(c);
}

static double calc_term(calc_t *c) {
    double v = calc_unary(c);
    for (;;) {
        if (c->err) return 0;
        calc_skip_ws(c);
        char op = c->s[c->i];
        if (op != '*' && op != '/') return v;
        c->i++;
        double r = calc_unary(c);
        if (c->err) return 0;
        if (op == '*') {
            v *= r;
        } else {
            if (r == 0) {
                c->err = "division by zero";
                return 0;
            }
            v /= r;
        }
        if (!isfinite(v)) {
            c->err = "result is not finite";
            return 0;
        }
    }
}

static double calc_term(calc_t *c);

static double calc_expr(calc_t *c) {
    double v = calc_term(c);
    for (;;) {
        if (c->err) return 0;
        calc_skip_ws(c);
        char op = c->s[c->i];
        if (op != '+' && op != '-') return v;
        c->i++;
        double r = calc_term(c);
        if (c->err) return 0;
        v = (op == '+') ? v + r : v - r;
        if (!isfinite(v)) {
            c->err = "result is not finite";
            return 0;
        }
    }
}

void tool_calc(const cJSON *args, buf_t *out, bool *is_error) {
    const char *expr = NULL;
    if (!bm_need_str(args, "expression", &expr, out)) {
        *is_error = true;
        return;
    }
    calc_t c = { expr, 0, NULL, {0}, 0 };
    double v = calc_expr(&c);
    calc_skip_ws(&c);
    if (!c.err && c.s[c.i] != '\0') c.err = "unexpected trailing input";
    if (c.err) {
        buf_appendf(out, "calc: %s at %zu", c.err, c.i);
        *is_error = true;
        return;
    }
    /* shortest round trip: %.17g never loses a bit, shorter ones are
       tried first so 0.1+0.2 prints 0.3 when it is one */
    char tmp[40];
    for (int prec = 10; prec <= 17; prec++) {
        snprintf(tmp, sizeof tmp, "%.*g", prec, v);
        if (strtod(tmp, NULL) == v) break;
    }
    buf_append_str(out, tmp);
}
