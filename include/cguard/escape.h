#ifndef CGUARD_ESCAPE_H
#define CGUARD_ESCAPE_H

#include "cguard/ir.h"

#include <stdbool.h>
#include <stddef.h>

/*
 * Escape analysis vocabulary: how a resource reference leaves the boundary of
 * the function that owns it.
 *
 * A pointer that escapes a function cannot automatically be considered a
 * temporary local borrow, and a resource that escapes leaves the function
 * without an intraprocedural release: leak reporting over the function's own
 * exit treats an escaped resource as possibly released elsewhere.
 *
 * The mechanisms cover the statically visible escape patterns of the current
 * layers:
 *
 *  - the resource flows to a return statement (the caller receives it);
 *  - the resource is stored into the object an out-parameter may point to
 *    (the caller's object receives it);
 *  - the resource is stored into global storage — directly (`g = p;`) or
 *    through a field or index of a global object (`g->f = p;`) — and is
 *    therefore reachable from anywhere in the program;
 *  - the resource is stored into the field slot of the function's own object
 *    (`own->f = p;`): the field slot dies with its base, so the record is
 *    kept only when the base resource itself escapes — a field of an object
 *    that leaves the function keeps its contents alive;
 *  - the resource is passed to an external or unresolved callee together
 *    with a function-pointer argument (a callback registration): the
 *    registered callback can make the callee retain its arguments past the
 *    call;
 *  - the resource is passed to an external or unresolved callee (an unknown
 *    function may retain it).
 *
 * Boundaries: a function pointer stored into a global or a field carries no
 * resource identity and records nothing; a callback dispatched through a
 * wrapper function (the pointer reaches the callee as a parameter) stays
 * unresolved; long-lived containers other than globals and field slots are
 * not modeled.
 *
 * Records are site-precise: the same resource escaping through two different
 * sites produces two records. Queries asking whether a resource escapes at
 * all are mechanism-agnostic.
 */

/* Sentinel for "no escape target" in cg_escape_record_t. */
#define CG_ESCAPE_NO_TARGET ((size_t)-1)

typedef enum cg_escape_mechanism {
    /* The resource flows to a return statement. */
    CG_ESCAPE_MECHANISM_RETURN = 0,
    /* The resource is stored into the object an out-parameter may point to. */
    CG_ESCAPE_MECHANISM_OUT_PARAM,
    /* The resource is passed to an external or unresolved callee. */
    CG_ESCAPE_MECHANISM_EXTERNAL_CALL,
    /* The resource is stored into global storage (directly or through a
     * field/index of a global object). */
    CG_ESCAPE_MECHANISM_GLOBAL,
    /* The resource is stored into the field slot of the function's own
     * object, whose storage outlives the function (the base escapes). */
    CG_ESCAPE_MECHANISM_FIELD,
    /* The resource is passed to an external or unresolved callee that is
     * also registered with a function-pointer callback. */
    CG_ESCAPE_MECHANISM_CALLBACK,
    /* The resource is passed to a new thread as the context argument of a
     * thread-spawn call (the thread may outlive the spawning function). No
     * synchronization is modeled: every spawn of an owned resource escapes. */
    CG_ESCAPE_MECHANISM_THREAD,
} cg_escape_mechanism_t;

typedef struct cg_escape_record {
    cg_escape_mechanism_t mechanism;
    /* Resource index of the escaping resource. */
    size_t resource;
    /* OUT_PARAM: the out-parameter index the resource is stored through;
     * GLOBAL: the module index of the global variable; FIELD: the index of
     * the field slot within its type; CG_ESCAPE_NO_TARGET otherwise. */
    size_t target;
    /* EXTERNAL_CALL/CALLBACK/THREAD: borrowed name of the callee the resource
     * was passed to, or NULL when the callee is an unresolved indirect call.
     * NULL otherwise. */
    const char *callee_name;
    /* Source-location span of the escape site. */
    cg_ir_span_t site;
    /* Borrowed anchor expression the escape was recorded at (the returned
     * value, the store target, or the call); explanations name it. */
    const cg_ir_expr_t *anchor;
} cg_escape_record_t;

/* A deduplicated list of escape records in recording order. A zeroed list is
 * empty. */
typedef struct cg_escape_list {
    cg_escape_record_t *records;
    size_t count;
    size_t capacity;
} cg_escape_list_t;

/*
 * Appends `record` to `list` unless an equal record is already present
 * (mechanism, resource, target, callee name, and anchor expression). Returns
 * false for NULL arguments or on allocation failure; the list keeps its
 * previous contents on failure.
 */
bool cg_escape_list_add(cg_escape_list_t *list, const cg_escape_record_t *record);

/* True when a record for `resource` is present, under any mechanism. */
bool cg_escape_list_contains(const cg_escape_list_t *list, size_t resource);

/* The human-readable name of `mechanism` ("return", "out-parameter",
 * "external call", "global", "struct field", "callback"); "unknown" for a
 * value outside the enumeration. */
const char *cg_escape_mechanism_name(cg_escape_mechanism_t mechanism);

#endif /* CGUARD_ESCAPE_H */
