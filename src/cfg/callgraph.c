#include "cguard/analysis.h"

#include "cguard/cfg.h"
#include "cguard/ir.h"

#include <stdlib.h>
#include <string.h>

/*
 * Call graph construction over an IR module and its per-function CFGs.
 *
 * Every module function becomes a node (in module order); external nodes
 * are appended for distinct callee names no module function defines. Call
 * sites are discovered by walking the expressions of every statement in
 * every block: structural statements contribute only their condition
 * expressions (their child statements were already placed into their own
 * blocks by the CFG builder), switch case values and declaration
 * initializers are scanned as well, and expression children are visited
 * recursively so nested calls are found.
 *
 * All storage is growable and owned by the graph; IR function names and
 * CFG statements are only referenced.
 */

typedef struct cg_call_graph_builder {
    cg_call_graph_t *graph;
    /* Per-node edge capacities, parallel to graph->nodes. */
    size_t *edge_caps;
    size_t edge_cap_slots;
    bool oom;
} cg_call_graph_builder_t;

static void *cg_cg_alloc(size_t size) {
    void *ptr = calloc(1, size);
    return ptr;
}

static bool cg_cg_grow_edge_caps(cg_call_graph_builder_t *builder, size_t needed) {
    if (needed <= builder->edge_cap_slots) {
        return true;
    }
    size_t new_slots = builder->edge_cap_slots == 0 ? 8 : builder->edge_cap_slots * 2;
    while (new_slots < needed) {
        new_slots *= 2;
    }
    size_t *grown = (size_t *)realloc((void *)builder->edge_caps, new_slots * sizeof(*grown));
    if (grown == NULL) {
        builder->oom = true;
        return false;
    }
    builder->edge_caps = grown;
    /* New slots stay zeroed: calloc-backed growth would double the work. */
    for (size_t idx = builder->edge_cap_slots; idx < new_slots; idx++) {
        builder->edge_caps[idx] = 0;
    }
    builder->edge_cap_slots = new_slots;
    return true;
}

/* Returns the node index for `name` among the module functions, or NO_NODE. */
static size_t cg_cg_find_module_node(const cg_ir_module_t *module, const char *name) {
    if (name == NULL) {
        return CG_CALL_GRAPH_NO_NODE;
    }
    size_t func_count = cg_ir_module_function_count(module);
    for (size_t idx = 0; idx < func_count; idx++) {
        const cg_ir_function_t *func = cg_ir_module_function_at(module, idx);
        if (func != NULL && func->name != NULL && strcmp(func->name, name) == 0) {
            return idx;
        }
    }
    return CG_CALL_GRAPH_NO_NODE;
}

/* Returns the index of the external node for `name`, adding it when new. */
static size_t cg_cg_find_or_add_external(cg_call_graph_builder_t *builder, const char *name) {
    cg_call_graph_t *graph = builder->graph;
    for (size_t idx = 0; idx < graph->node_count; idx++) {
        const cg_call_graph_node_t *node = &graph->nodes[idx];
        if (node->function == NULL && node->name != NULL && strcmp(node->name, name) == 0) {
            return idx;
        }
    }
    if (!cg_cg_grow_edge_caps(builder, graph->node_count + 1)) {
        return CG_CALL_GRAPH_NO_NODE;
    }
    cg_call_graph_node_t *grown = (cg_call_graph_node_t *)realloc(
        (void *)graph->nodes, (graph->node_count + 1) * sizeof(*grown));
    if (grown == NULL) {
        builder->oom = true;
        return CG_CALL_GRAPH_NO_NODE;
    }
    graph->nodes = grown;
    cg_call_graph_node_t *node = &graph->nodes[graph->node_count];
    /* realloc does not zero the new slot: initialize every field. */
    node->index = graph->node_count;
    node->function = NULL;
    node->name = name;
    node->is_definition = false;
    node->edges = NULL;
    node->edge_count = 0;
    graph->node_count++;
    graph->external_count++;
    return node->index;
}

static bool cg_cg_add_edge(cg_call_graph_builder_t *builder, size_t node_index,
                           cg_call_graph_edge_kind_t kind, size_t target, cg_ir_span_t site) {
    cg_call_graph_t *graph = builder->graph;
    if (node_index >= graph->node_count) {
        builder->oom = true;
        return false;
    }
    cg_call_graph_node_t *node = &graph->nodes[node_index];
    size_t needed = node->edge_count + 1;
    if (needed > builder->edge_caps[node_index]) {
        size_t new_cap =
            builder->edge_caps[node_index] == 0 ? 4 : builder->edge_caps[node_index] * 2;
        while (new_cap < needed) {
            new_cap *= 2;
        }
        cg_call_graph_edge_t *grown =
            (cg_call_graph_edge_t *)realloc((void *)node->edges, new_cap * sizeof(*grown));
        if (grown == NULL) {
            builder->oom = true;
            return false;
        }
        node->edges = grown;
        builder->edge_caps[node_index] = new_cap;
    }
    cg_call_graph_edge_t *edge = &node->edges[node->edge_count];
    edge->kind = kind;
    edge->target = target;
    edge->site = site;
    node->edge_count = needed;
    return true;
}

/* Records one call site against the node currently being scanned. */
static bool cg_cg_record_call(cg_call_graph_builder_t *builder, const cg_ir_module_t *module,
                              size_t caller_node, const cg_ir_expr_t *callee, cg_ir_span_t site) {
    if (callee != NULL && callee->kind == CG_IR_EXPR_FUNC_REF &&
        callee->as.func_ref.func_name != NULL) {
        const char *name = callee->as.func_ref.func_name;
        size_t module_node = cg_cg_find_module_node(module, name);
        if (module_node != CG_CALL_GRAPH_NO_NODE) {
            return cg_cg_add_edge(builder, caller_node, CG_CALL_GRAPH_EDGE_DIRECT, module_node,
                                  site);
        }
        size_t external_node = cg_cg_find_or_add_external(builder, name);
        if (external_node == CG_CALL_GRAPH_NO_NODE) {
            return false;
        }
        return cg_cg_add_edge(builder, caller_node, CG_CALL_GRAPH_EDGE_EXTERNAL, external_node,
                              site);
    }
    builder->graph->unresolved_call_count++;
    return cg_cg_add_edge(builder, caller_node, CG_CALL_GRAPH_EDGE_UNRESOLVED,
                          CG_CALL_GRAPH_NO_NODE, site);
}

static bool cg_cg_scan_expr(cg_call_graph_builder_t *builder, const cg_ir_module_t *module,
                            size_t caller_node, const cg_ir_expr_t *expr);

static bool cg_cg_scan_stmt(cg_call_graph_builder_t *builder, const cg_ir_module_t *module,
                            size_t caller_node, const cg_ir_stmt_t *stmt);

static bool cg_cg_scan_cases(cg_call_graph_builder_t *builder, const cg_ir_module_t *module,
                             size_t caller_node, const cg_ir_stmt_t *stmt) {
    const cg_ir_case_t *cases = stmt->as.switch_stmt.cases;
    size_t case_count = stmt->as.switch_stmt.case_count;
    for (size_t idx = 0; idx < case_count && !builder->oom; idx++) {
        for (size_t value_idx = 0; value_idx < cases[idx].value_count && !builder->oom;
             value_idx++) {
            if (!cg_cg_scan_expr(builder, module, caller_node, cases[idx].values[value_idx])) {
                return false;
            }
        }
    }
    return !builder->oom;
}

static bool cg_cg_scan_expr(cg_call_graph_builder_t *builder, const cg_ir_module_t *module,
                            size_t caller_node, const cg_ir_expr_t *expr) {
    if (expr == NULL) {
        return !builder->oom;
    }
    if (builder->oom) {
        return false;
    }
    switch (expr->kind) {
    case CG_IR_EXPR_CALL: {
        const cg_ir_expr_t *callee = expr->as.call.callee;
        if (!cg_cg_record_call(builder, module, caller_node, callee, expr->span)) {
            return false;
        }
        if (!cg_cg_scan_expr(builder, module, caller_node, callee)) {
            return false;
        }
        for (size_t idx = 0; idx < expr->as.call.arg_count && !builder->oom; idx++) {
            if (!cg_cg_scan_expr(builder, module, caller_node, expr->as.call.args[idx])) {
                return false;
            }
        }
        return !builder->oom;
    }
    case CG_IR_EXPR_ADDR_OF:
    case CG_IR_EXPR_DEREF:
        return cg_cg_scan_expr(builder, module, caller_node, expr->as.operand);
    case CG_IR_EXPR_CAST:
        return cg_cg_scan_expr(builder, module, caller_node, expr->as.cast.operand);
    case CG_IR_EXPR_UNARY:
        return cg_cg_scan_expr(builder, module, caller_node, expr->as.unary.operand);
    case CG_IR_EXPR_FIELD:
        return cg_cg_scan_expr(builder, module, caller_node, expr->as.field.base);
    case CG_IR_EXPR_INDEX:
        return cg_cg_scan_expr(builder, module, caller_node, expr->as.index.base) &&
               cg_cg_scan_expr(builder, module, caller_node, expr->as.index.index);
    case CG_IR_EXPR_BINARY:
        return cg_cg_scan_expr(builder, module, caller_node, expr->as.binary.lhs) &&
               cg_cg_scan_expr(builder, module, caller_node, expr->as.binary.rhs);
    default:
        /* Constants, var/func refs, and unknown expressions have no children. */
        return true;
    }
}

/*
 * Scans one statement's expressions. Child statements (branch bodies, loop
 * bodies and steps, case bodies, nested blocks) are not visited: the CFG
 * builder placed every statement into exactly one block, so they are
 * scanned on their own.
 */
static bool cg_cg_scan_stmt(cg_call_graph_builder_t *builder, const cg_ir_module_t *module,
                            size_t caller_node, const cg_ir_stmt_t *stmt) {
    if (stmt == NULL) {
        return !builder->oom;
    }
    if (builder->oom) {
        return false;
    }
    switch (stmt->kind) {
    case CG_IR_STMT_ASSIGN:
        return cg_cg_scan_expr(builder, module, caller_node, stmt->as.assign.target) &&
               cg_cg_scan_expr(builder, module, caller_node, stmt->as.assign.value);
    case CG_IR_STMT_EXPR:
        return cg_cg_scan_expr(builder, module, caller_node, stmt->as.expr_stmt.expr);
    case CG_IR_STMT_RETURN:
        return cg_cg_scan_expr(builder, module, caller_node, stmt->as.ret.value);
    case CG_IR_STMT_IF:
        return cg_cg_scan_expr(builder, module, caller_node, stmt->as.if_stmt.cond);
    case CG_IR_STMT_WHILE:
        return cg_cg_scan_expr(builder, module, caller_node, stmt->as.while_stmt.cond);
    case CG_IR_STMT_FOR:
        return cg_cg_scan_expr(builder, module, caller_node, stmt->as.for_stmt.cond);
    case CG_IR_STMT_SWITCH:
        return cg_cg_scan_expr(builder, module, caller_node, stmt->as.switch_stmt.cond) &&
               cg_cg_scan_cases(builder, module, caller_node, stmt);
    case CG_IR_STMT_DECL:
        return stmt->as.decl.variable != NULL &&
               cg_cg_scan_expr(builder, module, caller_node, stmt->as.decl.variable->initializer);
    default:
        /* Empty, block (flattened), jumps, break/continue, unknown. */
        return true;
    }
}

static bool cg_cg_scan_cfg(cg_call_graph_builder_t *builder, const cg_ir_module_t *module,
                           size_t node_index, const cg_cfg_t *cfg) {
    for (size_t idx = 0; idx < cfg->block_count && !builder->oom; idx++) {
        const cg_cfg_block_t *block = &cfg->blocks[idx];
        for (size_t stmt_idx = 0; stmt_idx < block->stmt_count && !builder->oom; stmt_idx++) {
            if (!cg_cg_scan_stmt(builder, module, node_index, block->stmts[stmt_idx])) {
                return false;
            }
        }
    }
    return !builder->oom;
}

/* Locates the module function index matching a CFG's borrowed function. */
static size_t cg_cg_find_cfg_owner(const cg_ir_module_t *module, const cg_cfg_t *cfg) {
    size_t func_count = cg_ir_module_function_count(module);
    for (size_t idx = 0; idx < func_count; idx++) {
        if (cg_ir_module_function_at(module, idx) == cfg->function) {
            return idx;
        }
    }
    return CG_CALL_GRAPH_NO_NODE;
}

/* Allocates and fills one node per module function, in module order. */
static bool cg_cg_init_module_nodes(cg_call_graph_t *graph, const cg_ir_module_t *module,
                                    size_t func_count) {
    if (func_count == 0) {
        return true;
    }
    graph->nodes = (cg_call_graph_node_t *)cg_cg_alloc(func_count * sizeof(*graph->nodes));
    if (graph->nodes == NULL) {
        return false;
    }
    graph->node_count = func_count;
    for (size_t idx = 0; idx < func_count; idx++) {
        const cg_ir_function_t *func = cg_ir_module_function_at(module, idx);
        cg_call_graph_node_t *node = &graph->nodes[idx];
        node->index = idx;
        node->function = func;
        node->name = func != NULL ? func->name : NULL;
        node->is_definition = func != NULL && func->is_definition;
    }
    return true;
}

/* Scans every provided CFG against its owning module function. */
static bool cg_cg_process_cfgs(cg_call_graph_builder_t *builder, const cg_ir_module_t *module,
                               size_t func_count, const cg_cfg_t *const *cfgs, size_t cfg_count,
                               bool *cfg_seen) {
    if (cfgs == NULL) {
        return true;
    }
    for (size_t idx = 0; idx < cfg_count; idx++) {
        const cg_cfg_t *cfg = cfgs[idx];
        if (cfg == NULL) {
            continue;
        }
        size_t owner =
            cfg->function != NULL ? cg_cg_find_cfg_owner(module, cfg) : CG_CALL_GRAPH_NO_NODE;
        if (owner == CG_CALL_GRAPH_NO_NODE || owner >= func_count || cfg_seen[owner]) {
            return false;
        }
        cfg_seen[owner] = true;
        if (!cg_cg_scan_cfg(builder, module, owner, cfg)) {
            return false;
        }
    }
    return true;
}

cg_call_graph_t *cg_call_graph_build(const cg_ir_module_t *module, const cg_cfg_t *const *cfgs,
                                     size_t cfg_count) {
    if (module == NULL) {
        return NULL;
    }
    size_t func_count = cg_ir_module_function_count(module);
    cg_call_graph_t *graph = (cg_call_graph_t *)cg_cg_alloc(sizeof(*graph));
    if (graph == NULL) {
        return NULL;
    }
    bool build_ok = cg_cg_init_module_nodes(graph, module, func_count);

    cg_call_graph_builder_t builder;
    memset(&builder, 0, sizeof(builder));
    builder.graph = graph;
    if (func_count > 0) {
        builder.edge_caps = (size_t *)cg_cg_alloc(func_count * sizeof(*builder.edge_caps));
        builder.edge_cap_slots = builder.edge_caps != NULL ? func_count : 0;
    }

    bool *cfg_seen = (bool *)cg_cg_alloc((func_count > 0 ? func_count : 1) * sizeof(*cfg_seen));
    build_ok = build_ok && cfg_seen != NULL && builder.edge_cap_slots == func_count;
    if (build_ok) {
        build_ok = cg_cg_process_cfgs(&builder, module, func_count, cfgs, cfg_count, cfg_seen);
    }

    free((void *)cfg_seen);
    free((void *)builder.edge_caps);
    if (!build_ok) {
        cg_call_graph_free(graph);
        return NULL;
    }
    return graph;
}

void cg_call_graph_free(cg_call_graph_t *graph) {
    if (graph == NULL) {
        return;
    }
    for (size_t idx = 0; idx < graph->node_count; idx++) {
        free(graph->nodes[idx].edges);
    }
    free(graph->nodes);
    free(graph);
}