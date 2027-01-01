#include "cguard/ownership.h"

#include "cguard/analysis.h"
#include "cguard/contracts.h"
#include "cguard/ir.h"

#include <stdlib.h>
#include <string.h>

/*
 * Resource modeling over the flow-sensitive points-to solution (see
 * cguard/ownership.h): the allocation/release primitives are recognized by
 * exact function-reference name; the points-to engine models a recognized
 * allocation call in value position as the call site's CG_PT_OBJECT_HEAP
 * object, and the flow engine resolves free/realloc operations into effects
 * naming the objects they may have acted upon. This layer turns those pieces
 * into resources: one abstract resource per modeled heap object, lifecycle
 * states resolved from the effects (FREE -> FREED, REPLACE -> MOVED; both
 * absorb), and pointer-resource queries over points-to sets.
 */

/* The fixed primitives: the initial allocation set plus the release
 * primitive. Their recognition is dedicated (the kinds drive engine
 * semantics); the built-in contract models extend the recognized set below. */
static const char *const ALLOC_NAME_MALLOC = "malloc";
static const char *const ALLOC_NAME_CALLOC = "calloc";
static const char *const ALLOC_NAME_REALLOC = "realloc";
static const char *const RELEASE_NAME_FREE = "free";

/* --- Primitive recognition --- */

/* The function reference of a call's callee, or NULL when the callee is not
 * a plain function reference (casts and function pointers do not resolve). */
static const cg_ir_expr_t *cg_resource_call_callee(const cg_ir_expr_t *call) {
    if (call == NULL || call->kind != CG_IR_EXPR_CALL) {
        return NULL;
    }
    const cg_ir_expr_t *callee = call->as.call.callee;
    if (callee == NULL || callee->kind != CG_IR_EXPR_FUNC_REF) {
        return NULL;
    }
    return callee;
}

static const char *cg_resource_call_name(const cg_ir_expr_t *call) {
    const cg_ir_expr_t *callee = cg_resource_call_callee(call);
    return callee != NULL ? callee->as.func_ref.func_name : NULL;
}

bool cg_resource_call_alloc_kind(const cg_ir_expr_t *call, cg_resource_alloc_kind_t *kind,
                                 const cg_contract_registry_t *contracts) {
    if (kind == NULL) {
        return false;
    }
    const char *name = cg_resource_call_name(call);
    if (name == NULL) {
        return false;
    }
    if (strcmp(name, ALLOC_NAME_MALLOC) == 0) {
        *kind = CG_RESOURCE_ALLOC_MALLOC;
        return true;
    }
    if (strcmp(name, ALLOC_NAME_CALLOC) == 0) {
        *kind = CG_RESOURCE_ALLOC_CALLOC;
        return true;
    }
    if (strcmp(name, ALLOC_NAME_REALLOC) == 0) {
        *kind = CG_RESOURCE_ALLOC_REALLOC;
        return true;
    }
    /* Library models extend the recognized set: a contract whose return is
     * owned makes the call an allocation primitive. */
    const cg_contract_t *contract = cg_contract_find(contracts, name);
    if (contract != NULL && contract->has_return &&
        contract->return_behavior == CG_CONTRACT_RETURN_OWNED) {
        *kind = CG_RESOURCE_ALLOC_OTHER;
        return true;
    }
    return false;
}

bool cg_resource_call_is_release(const cg_ir_expr_t *call,
                                 const cg_contract_registry_t *contracts) {
    const char *name = cg_resource_call_name(call);
    if (name == NULL) {
        return false;
    }
    if (strcmp(name, RELEASE_NAME_FREE) == 0) {
        return true;
    }
    /* A library model with a consumed parameter releases its argument: the
     * callee takes ownership, so the caller's resource dies with the call. */
    const cg_contract_t *contract = cg_contract_find(contracts, name);
    if (contract == NULL) {
        return false;
    }
    for (size_t idx = 0; idx < contract->parameter_count; idx++) {
        if (contract->parameters[idx].behavior == CG_CONTRACT_PARAM_CONSUME) {
            return true;
        }
    }
    return false;
}

/* --- Solution building --- */

/* True for a node that is a modeled allocation's heap object. */
static bool cg_resource_is_heap_node(const cg_pt_node_t *node) {
    return node->kind == CG_PT_NODE_OBJECT && node->object_kind == CG_PT_OBJECT_HEAP &&
           node->allocation != NULL;
}

/* The resource whose object node is `object`, or NULL when no resource owns
 * the object. */
static const cg_resource_t *cg_resource_find_object(const cg_resource_solution_t *solution,
                                                    size_t object) {
    for (size_t idx = 0; idx < solution->resource_count; idx++) {
        if (solution->resources[idx].object_node == object) {
            return &solution->resources[idx];
        }
    }
    return NULL;
}

/* One resource per modeled heap object, in node order. */
static bool cg_resource_collect(cg_resource_solution_t *solution,
                                const cg_contract_registry_t *contracts) {
    const cg_pt_solution_t *base = &solution->points_to->base;
    size_t heap_count = 0;
    for (size_t idx = 0; idx < base->node_count; idx++) {
        if (cg_resource_is_heap_node(&base->nodes[idx])) {
            heap_count++;
        }
    }
    if (heap_count > 0) {
        solution->resources = (cg_resource_t *)calloc(heap_count, sizeof(*solution->resources));
        if (solution->resources == NULL) {
            return false;
        }
    }
    for (size_t idx = 0; idx < base->node_count; idx++) {
        const cg_pt_node_t *node = &base->nodes[idx];
        if (!cg_resource_is_heap_node(node)) {
            continue;
        }
        cg_resource_t *resource = &solution->resources[solution->resource_count];
        cg_resource_alloc_kind_t kind = CG_RESOURCE_ALLOC_MALLOC;
        /* Heap nodes exist only for recognized allocation calls, so the
         * kind lookup cannot fail here. */
        (void)cg_resource_call_alloc_kind(node->allocation, &kind, contracts);
        resource->index = solution->resource_count;
        resource->alloc_kind = kind;
        resource->state = CG_RESOURCE_STATE_OWNED;
        resource->object_node = node->index;
        resource->call = node->allocation;
        resource->site = node->allocation->span;
        solution->resource_count++;
    }
    return true;
}

/* Resolves the solution's effects into lifecycle states. FREED and MOVED
 * absorb in this layer: a transition applies only from OWNED (the first
 * effect naming the resource wins), and effects over non-resource objects
 * (stack/global/unknown/field objects) change nothing. */
static void cg_resource_apply_effects(cg_resource_solution_t *solution) {
    const cg_pt_flow_solution_t *points_to = solution->points_to;
    for (size_t res = 0; res < solution->resource_count; res++) {
        cg_resource_t *resource = &solution->resources[res];
        if (resource->state != CG_RESOURCE_STATE_OWNED) {
            continue;
        }
        for (size_t idx = 0; idx < points_to->effect_count; idx++) {
            const cg_pt_effect_t *effect = &points_to->effects[idx];
            if (effect->object != resource->object_node) {
                continue;
            }
            resource->state = effect->kind == CG_PT_EFFECT_FREE ? CG_RESOURCE_STATE_FREED
                                                                : CG_RESOURCE_STATE_MOVED;
            break;
        }
    }
}

cg_resource_solution_t *cg_resource_solve(const cg_pt_flow_solution_t *points_to,
                                          const cg_contract_registry_t *contracts) {
    if (points_to == NULL || points_to->base.module == NULL) {
        return NULL;
    }
    cg_resource_solution_t *solution = (cg_resource_solution_t *)calloc(1, sizeof(*solution));
    if (solution == NULL) {
        return NULL;
    }
    solution->module = points_to->base.module;
    solution->points_to = points_to;
    if (!cg_resource_collect(solution, contracts)) {
        cg_resource_solution_free(solution);
        return NULL;
    }
    cg_resource_apply_effects(solution);
    solution->converged = true;
    return solution;
}

void cg_resource_solution_free(cg_resource_solution_t *solution) {
    if (solution == NULL) {
        return;
    }
    free(solution->resources);
    solution->resources = NULL;
    solution->resource_count = 0;
    free(solution);
}

/* --- Queries --- */

const cg_resource_t *cg_resource_at(const cg_resource_solution_t *solution, size_t index) {
    if (solution == NULL || index >= solution->resource_count) {
        return NULL;
    }
    return &solution->resources[index];
}

cg_resource_state_t cg_resource_state(const cg_resource_solution_t *solution, size_t index) {
    const cg_resource_t *resource = cg_resource_at(solution, index);
    return resource != NULL ? resource->state : CG_RESOURCE_STATE_UNKNOWN;
}

size_t cg_resource_variable_count(const cg_resource_solution_t *solution,
                                  const cg_ir_variable_t *variable) {
    if (solution == NULL || variable == NULL) {
        return 0;
    }
    const cg_pt_node_t *node = cg_pt_flow_find_variable_node(solution->points_to, variable);
    if (node == NULL) {
        return 0;
    }
    size_t count = 0;
    for (size_t idx = 0; idx < node->point_to_count; idx++) {
        if (cg_resource_find_object(solution, node->points_to[idx]) != NULL) {
            count++;
        }
    }
    return count;
}

const cg_resource_t *cg_resource_variable_at(const cg_resource_solution_t *solution,
                                             const cg_ir_variable_t *variable, size_t position) {
    if (solution == NULL || variable == NULL) {
        return NULL;
    }
    const cg_pt_node_t *node = cg_pt_flow_find_variable_node(solution->points_to, variable);
    if (node == NULL) {
        return NULL;
    }
    size_t seen = 0;
    for (size_t idx = 0; idx < node->point_to_count; idx++) {
        const cg_resource_t *resource = cg_resource_find_object(solution, node->points_to[idx]);
        if (resource == NULL) {
            continue;
        }
        if (seen == position) {
            return resource;
        }
        seen++;
    }
    return NULL;
}