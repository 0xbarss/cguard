#include "cguard/analysis.h"

#include "cguard/ir.h"

#include <stddef.h>

/*
 * Alias queries over points-to solutions.
 *
 * The classification is set-based and deliberately conservative:
 *  - MUST: both sets are the same single object — the pointers provably
 *    reference one object (a NULL state is not distinguished from pointing,
 *    so the guarantee reads "when both are non-NULL, they reference the same
 *    storage").
 *  - MAY: the sets share at least one possible pointee.
 *  - NO: both sets are non-empty and disjoint. An empty set proves nothing
 *    (parameters under no interprocedural flow, never-assigned pointers, and
 *    values the analysis does not model), so NO requires both sides to have
 *    at least one possible pointee.
 *  - UNKNOWN: anything else, including missing nodes and invalid input —
 *    explicit uncertainty instead of a silent safety assumption.
 *
 * cg_alias_query runs over the flow-insensitive solution (any program
 * point); cg_alias_query_at runs over a flow-sensitive solution at a block's
 * OUT state, for variables of one function.
 */

static cg_alias_result_t cg_alias_classify(const cg_pt_set_t *left, const cg_pt_set_t *right) {
    if (left == NULL || right == NULL) {
        return CG_ALIAS_UNKNOWN;
    }
    if (left->count == 0 || right->count == 0) {
        return CG_ALIAS_UNKNOWN;
    }
    bool intersects = false;
    for (size_t idx = 0; idx < left->count && !intersects; idx++) {
        for (size_t other = 0; other < right->count; other++) {
            if (left->items[idx] == right->items[other]) {
                intersects = true;
                break;
            }
        }
    }
    if (!intersects) {
        return CG_ALIAS_NO;
    }
    if (left->count == 1 && right->count == 1 && left->items[0] == right->items[0]) {
        return CG_ALIAS_MUST;
    }
    return CG_ALIAS_MAY;
}

/* A set view over a solution node's points-to array. */
static cg_pt_set_t cg_alias_set_view(const cg_pt_node_t *node) {
    cg_pt_set_t view;
    view.items = node->points_to;
    view.count = node->point_to_count;
    view.capacity = node->point_to_capacity;
    return view;
}

cg_alias_result_t cg_alias_query(const cg_pt_solution_t *solution, const cg_ir_variable_t *left,
                                 const cg_ir_variable_t *right) {
    const cg_pt_node_t *left_node = cg_pt_find_variable_node(solution, left);
    const cg_pt_node_t *right_node = cg_pt_find_variable_node(solution, right);
    if (left_node == NULL || right_node == NULL) {
        return CG_ALIAS_UNKNOWN;
    }
    cg_pt_set_t left_view = cg_alias_set_view(left_node);
    cg_pt_set_t right_view = cg_alias_set_view(right_node);
    return cg_alias_classify(&left_view, &right_view);
}

cg_alias_result_t cg_alias_query_at(const cg_pt_flow_solution_t *solution,
                                    const cg_ir_variable_t *left, const cg_ir_variable_t *right,
                                    size_t block) {
    const cg_pt_node_t *left_node = cg_pt_flow_find_variable_node(solution, left);
    const cg_pt_node_t *right_node = cg_pt_flow_find_variable_node(solution, right);
    if (left_node == NULL || right_node == NULL) {
        return CG_ALIAS_UNKNOWN;
    }
    /* Point queries are per-function: the variables must belong to the same
     * function so one block indexes both states. */
    if (left_node->function != right_node->function) {
        return CG_ALIAS_UNKNOWN;
    }
    const cg_pt_set_t *left_set = cg_pt_flow_points_to_at(solution, left_node, block);
    const cg_pt_set_t *right_set = cg_pt_flow_points_to_at(solution, right_node, block);
    return cg_alias_classify(left_set, right_set);
}