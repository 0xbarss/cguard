#include "test_harness.h"

#include "cguard/config.h"
#include "cguard/contracts.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Configuration schema tests: the strict TOML-subset parser and the contract
 * schema validation. Every acceptance path pins the validated document; every
 * rejection path pins the issue (line and message), and the accumulation of
 * issues across one malformed document proves the recovery contract.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

/* Parses `text` and requires acceptance; prints the issues and returns NULL
 * on rejection (the caller returns). */
static cg_config_t *parse_required_ok(cg_test_runner_t *runner, const char *text) {
    cg_config_issue_t *issues = NULL;
    size_t issue_count = 0;
    cg_config_t *config = cg_config_parse_string(text, &issues, &issue_count);
    bool accepted = config != NULL && issues == NULL && issue_count == 0;
    if (!accepted) {
        (void)fprintf(stderr, "unexpected rejection with %zu issue(s):\n", issue_count);
        for (size_t idx = 0; issues != NULL && idx < issue_count; idx++) {
            (void)fprintf(stderr, "  %zu:%zu: %s\n", issues[idx].line, issues[idx].column,
                          issues[idx].message);
        }
        runner->failed++;
    }
    cg_config_issues_free(issues, issue_count);
    return accepted ? config : NULL;
}

/* Parses `text` and requires rejection with exactly `expected_count` issues;
 * returns the owned issue list (the caller frees it) or NULL on a wrong
 * count. */
static cg_config_issue_t *parse_required_rejected(cg_test_runner_t *runner, const char *text,
                                                  size_t expected_count) {
    cg_config_issue_t *issues = NULL;
    size_t issue_count = 0;
    cg_config_t *config = cg_config_parse_string(text, &issues, &issue_count);
    bool rejected = config == NULL && issue_count == expected_count;
    if (!rejected) {
        (void)fprintf(stderr, "expected %zu issue(s), got %zu:\n", expected_count, issue_count);
        for (size_t idx = 0; issues != NULL && idx < issue_count; idx++) {
            (void)fprintf(stderr, "  %zu:%zu: %s\n", issues[idx].line, issues[idx].column,
                          issues[idx].message);
        }
        runner->failed++;
    }
    cg_config_free(config);
    if (!rejected) {
        cg_config_issues_free(issues, issue_count);
        return NULL;
    }
    return issues;
}

/* Requires exactly one issue matching `line` and `message`. */
static bool check_single_issue(cg_config_issue_t *issues, size_t line, const char *message) {
    if (strcmp(issues[0].message, message) != 0 || issues[0].line != line) {
        (void)fprintf(stderr, "expected %zu:'%s', got %zu:'%s'\n", line, message, issues[0].line,
                      issues[0].message);
        return false;
    }
    return true;
}

static int test_empty_document(cg_test_runner_t *runner) {
    cg_config_t *config = parse_required_ok(runner, "");
    if (config == NULL) {
        return 1;
    }
    CG_TEST_ASSERT(runner, config->function_count == 0 && config->functions == NULL);
    cg_config_free(config);

    config = parse_required_ok(runner, "  \n\n# only comments\n\n");
    if (config == NULL) {
        return 1;
    }
    CG_TEST_ASSERT(runner, config->function_count == 0);
    cg_config_free(config);
    return 0;
}

static int test_single_contract(cg_test_runner_t *runner) {
    cg_config_t *config =
        parse_required_ok(runner, "[functions.strdup]\n"
                                  "return = \"owned\"\n"
                                  "parameters = [{ index = 0, behavior = \"borrow\" }]\n");
    if (config == NULL) {
        return 1;
    }
    CG_TEST_ASSERT(runner, config->function_count == 1);
    if (config->function_count != 1) {
        cg_config_free(config);
        return 1;
    }
    const cg_config_function_t *function = &config->functions[0];
    CG_TEST_ASSERT(runner, strcmp(function->name, "strdup") == 0);
    CG_TEST_ASSERT(runner, function->has_return);
    CG_TEST_ASSERT(runner, function->return_behavior == CG_CONTRACT_RETURN_OWNED);
    CG_TEST_ASSERT(runner, function->parameter_count == 1);
    if (function->parameter_count == 1) {
        CG_TEST_ASSERT(runner, function->parameters[0].index == 0);
        CG_TEST_ASSERT(runner, function->parameters[0].behavior == CG_CONTRACT_PARAM_BORROW);
    }
    cg_config_free(config);
    return 0;
}

static int test_multiline_parameters_keep_written_order(cg_test_runner_t *runner) {
    cg_config_t *config = parse_required_ok(runner, "[functions.release]\n"
                                                    "parameters = [\n"
                                                    "    { index = 1, behavior = \"consume\" },\n"
                                                    "    { index = 0, behavior = \"borrow\" },\n"
                                                    "]\n");
    if (config == NULL) {
        return 1;
    }
    CG_TEST_ASSERT(runner, config->function_count == 1);
    const cg_config_function_t *function = &config->functions[0];
    CG_TEST_ASSERT(runner, function->parameter_count == 2);
    if (function->parameter_count == 2) {
        CG_TEST_ASSERT(runner, function->parameters[0].index == 1);
        CG_TEST_ASSERT(runner, function->parameters[0].behavior == CG_CONTRACT_PARAM_CONSUME);
        CG_TEST_ASSERT(runner, function->parameters[1].index == 0);
        CG_TEST_ASSERT(runner, function->parameters[1].behavior == CG_CONTRACT_PARAM_BORROW);
    }
    cg_config_free(config);
    return 0;
}

static int test_comments_and_quoted_names(cg_test_runner_t *runner) {
    cg_config_t *config = parse_required_ok(runner, "# leading comment\n"
                                                    "[functions.a]\n"
                                                    "return = \"owned\"  # trailing comment\n"
                                                    "\n"
                                                    "[functions.\"b-c\"]\n"
                                                    "parameters = []\n");
    if (config == NULL) {
        return 1;
    }
    CG_TEST_ASSERT(runner, config->function_count == 2);
    if (config->function_count == 2) {
        CG_TEST_ASSERT(runner, strcmp(config->functions[0].name, "a") == 0);
        CG_TEST_ASSERT(runner, config->functions[0].has_return);
        CG_TEST_ASSERT(runner, config->functions[0].return_behavior == CG_CONTRACT_RETURN_OWNED);
        CG_TEST_ASSERT(runner, strcmp(config->functions[1].name, "b-c") == 0);
        CG_TEST_ASSERT(runner, !config->functions[1].has_return);
        CG_TEST_ASSERT(runner, config->functions[1].parameter_count == 0);
    }
    cg_config_free(config);
    return 0;
}

static int test_crlf_line_endings(cg_test_runner_t *runner) {
    cg_config_t *config = parse_required_ok(runner, "[functions.f]\r\n"
                                                    "return = \"borrowed\"\r\n");
    if (config == NULL) {
        return 1;
    }
    CG_TEST_ASSERT(runner, config->function_count == 1);
    CG_TEST_ASSERT(runner, config->functions[0].has_return);
    CG_TEST_ASSERT(runner, config->functions[0].return_behavior == CG_CONTRACT_RETURN_BORROWED);
    cg_config_free(config);
    return 0;
}

static int test_invalid_inputs(cg_test_runner_t *runner) {
    CG_TEST_ASSERT(runner, cg_config_parse_string(NULL, NULL, NULL) == NULL);
    cg_config_issue_t *issues = (cg_config_issue_t *)0x1;
    size_t issue_count = 99;
    CG_TEST_ASSERT(runner, cg_config_parse_string(NULL, &issues, &issue_count) == NULL);
    CG_TEST_ASSERT(runner, issues == NULL && issue_count == 0);

    cg_config_t *config = parse_required_ok(runner, "[functions.f]\nreturn = \"owned\"\n");
    if (config == NULL) {
        return 1;
    }
    /* The out-params accept NULL: acceptance and rejection both survive. */
    cg_config_t *no_out_params =
        cg_config_parse_string("[functions.f]\nreturn = \"owned\"\n", NULL, NULL);
    CG_TEST_ASSERT(runner, no_out_params != NULL);
    cg_config_free(no_out_params);
    CG_TEST_ASSERT(runner, cg_config_parse_string("garbage = 1\n", NULL, NULL) == NULL);
    cg_config_free(config);
    return 0;
}

static int test_unsupported_table(cg_test_runner_t *runner) {
    cg_config_issue_t *issues = parse_required_rejected(runner, "[analysis]\n", 1);
    if (issues == NULL) {
        return 1;
    }
    bool matches = check_single_issue(
        issues, 1, "unsupported table 'analysis' (only [functions.NAME] tables are supported)");
    cg_config_issues_free(issues, 1);
    CG_TEST_ASSERT(runner, matches);
    return matches ? 0 : 1;
}

static int test_table_without_name(cg_test_runner_t *runner) {
    cg_config_issue_t *issues = parse_required_rejected(runner, "[functions]\n", 1);
    if (issues == NULL) {
        return 1;
    }
    bool matches = check_single_issue(issues, 1, "expected '.' after 'functions' in table header");
    cg_config_issues_free(issues, 1);
    CG_TEST_ASSERT(runner, matches);
    return matches ? 0 : 1;
}

static int test_unknown_key(cg_test_runner_t *runner) {
    cg_config_issue_t *issues = parse_required_rejected(runner, "[functions.f]\nmode = 1\n", 1);
    if (issues == NULL) {
        return 1;
    }
    bool matches = check_single_issue(issues, 2, "unknown key 'mode' in contract for 'f'");
    cg_config_issues_free(issues, 1);
    CG_TEST_ASSERT(runner, matches);
    return matches ? 0 : 1;
}

static int test_key_outside_table(cg_test_runner_t *runner) {
    cg_config_issue_t *issues = parse_required_rejected(runner, "return = \"owned\"\n", 1);
    if (issues == NULL) {
        return 1;
    }
    bool matches = check_single_issue(issues, 1, "key 'return' outside a [functions.NAME] table");
    cg_config_issues_free(issues, 1);
    CG_TEST_ASSERT(runner, matches);
    return matches ? 0 : 1;
}

static int test_unknown_behavior_and_return(cg_test_runner_t *runner) {
    cg_config_issue_t *issues = parse_required_rejected(
        runner, "[functions.f]\nparameters = [{ index = 0, behavior = \"steal\" }]\n", 1);
    if (issues == NULL) {
        return 1;
    }
    bool matches = check_single_issue(
        issues, 2, "unknown parameter behavior 'steal' (expected \"consume\" or \"borrow\")");
    cg_config_issues_free(issues, 1);

    issues = parse_required_rejected(runner, "[functions.f]\nreturn = \"shared\"\n", 1);
    if (issues == NULL) {
        return 1;
    }
    bool return_matches = check_single_issue(
        issues, 2, "unknown return behavior 'shared' (expected \"owned\" or \"borrowed\")");
    cg_config_issues_free(issues, 1);
    CG_TEST_ASSERT(runner, matches && return_matches);
    return (matches && return_matches) ? 0 : 1;
}

static int test_duplicate_function_and_keys(cg_test_runner_t *runner) {
    cg_config_issue_t *issues =
        parse_required_rejected(runner, "[functions.f]\nreturn = \"owned\"\n[functions.f]\n", 1);
    if (issues == NULL) {
        return 1;
    }
    bool matches = check_single_issue(issues, 3, "duplicate contract for function 'f'");
    cg_config_issues_free(issues, 1);

    issues = parse_required_rejected(runner,
                                     "[functions.f]\n"
                                     "return = \"owned\"\n"
                                     "return = \"borrowed\"\n",
                                     1);
    if (issues == NULL) {
        return 1;
    }
    bool key_matches = check_single_issue(issues, 3, "duplicate 'return' key in contract for 'f'");
    cg_config_issues_free(issues, 1);
    CG_TEST_ASSERT(runner, matches && key_matches);
    return (matches && key_matches) ? 0 : 1;
}

static int test_parameter_index_rules(cg_test_runner_t *runner) {
    cg_config_issue_t *issues = parse_required_rejected(
        runner,
        "[functions.f]\nparameters = [{ index = 0, behavior = \"consume\" },"
        " { index = 0, behavior = \"borrow\" }]\n",
        1);
    if (issues == NULL) {
        return 1;
    }
    bool duplicate = check_single_issue(issues, 2, "duplicate parameter index 0");
    cg_config_issues_free(issues, 1);

    issues = parse_required_rejected(
        runner, "[functions.f]\nparameters = [{ index = -1, behavior = \"consume\" }]\n", 1);
    if (issues == NULL) {
        return 1;
    }
    bool negative = check_single_issue(issues, 2, "parameter index must not be negative");
    cg_config_issues_free(issues, 1);

    issues = parse_required_rejected(
        runner, "[functions.f]\nparameters = [{ behavior = \"consume\" }]\n", 1);
    if (issues == NULL) {
        return 1;
    }
    bool missing_index = check_single_issue(issues, 2, "parameter entry is missing 'index'");
    cg_config_issues_free(issues, 1);

    issues = parse_required_rejected(runner, "[functions.f]\nparameters = [{ index = 0 }]\n", 1);
    if (issues == NULL) {
        return 1;
    }
    bool missing_behavior = check_single_issue(issues, 2, "parameter entry is missing 'behavior'");
    cg_config_issues_free(issues, 1);

    issues = parse_required_rejected(
        runner, "[functions.f]\nparameters = [{ index = 0, behavior = \"consume\", extra = 1 }]\n",
        1);
    if (issues == NULL) {
        return 1;
    }
    bool unknown_entry_key =
        check_single_issue(issues, 2, "unknown key 'extra' in parameter entry");
    cg_config_issues_free(issues, 1);

    bool all = duplicate && negative && missing_index && missing_behavior && unknown_entry_key;
    CG_TEST_ASSERT(runner, all);
    return all ? 0 : 1;
}

static int test_type_errors(cg_test_runner_t *runner) {
    struct {
        const char *text;
        const char *message;
    } cases[] = {
        {
            "[functions.f]\nreturn = 5\n",
            "'return' expects a string value",
        },
        {
            "[functions.f]\nreturn = true\n",
            "'return' expects a string value",
        },
        {"[functions.f]\nparameters = \"x\"\n", "'parameters' expects an array of inline tables"},
        {
            "[functions.f]\nparameters = [5]\n",
            "parameter entry must be an inline table",
        },
        {
            "[functions.f]\nparameters = [{ index = \"zero\", behavior = \"consume\" }]\n",
            "'index' expects an integer value",
        },
        {
            "[functions.f]\nparameters = [{ index = true, behavior = \"consume\" }]\n",
            "'index' expects an integer value",
        },
        {
            "[functions.f]\nparameters = [{ index = 0, behavior = 5 }]\n",
            "'behavior' expects a string value",
        },
    };
    bool all = true;
    for (size_t idx = 0; idx < sizeof(cases) / sizeof(cases[0]); idx++) {
        cg_config_issue_t *issues = parse_required_rejected(runner, cases[idx].text, 1);
        if (issues == NULL) {
            all = false;
            continue;
        }
        all = check_single_issue(issues, 2, cases[idx].message) && all;
        cg_config_issues_free(issues, 1);
    }
    CG_TEST_ASSERT(runner, all);
    return all ? 0 : 1;
}

static int test_syntax_errors(cg_test_runner_t *runner) {
    struct {
        const char *text;
        size_t line;
        const char *message;
    } cases[] = {
        {"[functions.f\n", 1, "expected ']' to close the table header"},
        {"[functions.f]\nreturn = \"owned\n", 2, "unterminated string"},
        {"[functions.f]\nreturn = \"o\\wned\"\n", 2, "unsupported escape sequence"},
        {"[functions.f]\nparameters = [1, 2\n", 2, "unterminated array"},
        {
            "[functions.f]\nparameters = [{ index = 0, behavior = \"consume\" }"
            " { index = 1, behavior = \"borrow\" }]\n",
            2,
            "expected ',' or ']' in array",
        },
        {
            "[functions.f]\nparameters = [{ index = 0, behavior = \"consume\", }]\n",
            2,
            "expected a key after ',' in inline table",
        },
        {
            "[functions.f]\nreturn\n",
            2,
            "expected '=' after key 'return'",
        },
        {
            "[functions.f]\nreturn = \n",
            2,
            "expected a value",
        },
        {"@garbage\n", 1, "expected a key or a '[functions.NAME]' table header"},
        {"[functions.f] junk\n", 1, "unexpected content after table header"},
        {"[functions.f]\nreturn = \"owned\" extra\n", 2, "unexpected content after key-value pair"},
    };
    bool all = true;
    for (size_t idx = 0; idx < sizeof(cases) / sizeof(cases[0]); idx++) {
        cg_config_issue_t *issues = parse_required_rejected(runner, cases[idx].text, 1);
        if (issues == NULL) {
            all = false;
            continue;
        }
        all = check_single_issue(issues, cases[idx].line, cases[idx].message) && all;
        cg_config_issues_free(issues, 1);
    }
    CG_TEST_ASSERT(runner, all);
    return all ? 0 : 1;
}

/* A malformed nested construct reports the inner problem and the closers the
 * recovery could not reach: the issues accumulate across the structures. */
static int test_nested_recovery_cascades(cg_test_runner_t *runner) {
    cg_config_issue_t *issues =
        parse_required_rejected(runner, "[functions.f]\nparameters = [{ index = 0\n", 2);
    if (issues == NULL) {
        return 1;
    }
    bool first = issues[0].line == 2 && strcmp(issues[0].message, "unterminated inline table") == 0;
    bool second = issues[1].line == 2 && strcmp(issues[1].message, "unterminated array") == 0;
    if (!first || !second) {
        (void)fprintf(stderr,
                      "expected 'unterminated inline table' + 'unterminated array', "
                      "got '%s' + '%s'\n",
                      issues[0].message, issues[1].message);
    }
    cg_config_issues_free(issues, 2);

    issues = parse_required_rejected(
        runner, "[functions.f]\nparameters = [{ index = 99999999999999999999999999 }]\n", 3);
    if (issues == NULL) {
        return 1;
    }
    bool overflow = issues[0].line == 2 && strcmp(issues[0].message, "integer out of range") == 0;
    bool cascade = issues[1].line == 2 &&
                   strcmp(issues[1].message, "unterminated inline table") == 0 &&
                   issues[2].line == 2 && strcmp(issues[2].message, "unterminated array") == 0;
    if (!cascade) {
        (void)fprintf(stderr, "cascade issues mismatch: '%s' / '%s'\n", issues[1].message,
                      issues[2].message);
    }
    cg_config_issues_free(issues, 3);
    bool all = first && second && overflow && cascade;
    CG_TEST_ASSERT(runner, all);
    return all ? 0 : 1;
}

static int test_issue_accumulation(cg_test_runner_t *runner) {
    cg_config_issue_t *issues = parse_required_rejected(runner,
                                                        "[functions.a]\n"
                                                        "return = \"owned\"\n"
                                                        "return = \"borrowed\"\n"
                                                        "\n"
                                                        "[functions.b]\n"
                                                        "mode = 1\n",
                                                        2);
    if (issues == NULL) {
        return 1;
    }
    bool first = check_single_issue(issues, 3, "duplicate 'return' key in contract for 'a'");
    bool second = issues[1].line == 6 &&
                  strcmp(issues[1].message, "unknown key 'mode' in contract for 'b'") == 0;
    if (!second) {
        (void)fprintf(stderr, "second issue expected 6:'unknown key...', got %zu:'%s'\n",
                      issues[1].line, issues[1].message);
    }
    cg_config_issues_free(issues, 2);
    CG_TEST_ASSERT(runner, first && second);
    return (first && second) ? 0 : 1;
}

static int test_file_loader(cg_test_runner_t *runner) {
    char path[512];
    (void)snprintf(path, sizeof(path), "%s/config_valid.toml", CGUARD_TEST_FIXTURES_DIR);
    cg_config_t *config = cg_config_parse_file(path, NULL, NULL);
    CG_TEST_ASSERT(runner, config != NULL);
    if (config == NULL) {
        return 1;
    }
    CG_TEST_ASSERT(runner, config->function_count == 2);
    if (config->function_count == 2) {
        CG_TEST_ASSERT(runner, strcmp(config->functions[0].name, "release_buffer") == 0);
        CG_TEST_ASSERT(runner, config->functions[0].parameter_count == 1);
        if (config->functions[0].parameter_count == 1) {
            CG_TEST_ASSERT(runner, config->functions[0].parameters[0].index == 0);
            CG_TEST_ASSERT(runner, config->functions[0].parameters[0].behavior ==
                                       CG_CONTRACT_PARAM_CONSUME);
        }
        CG_TEST_ASSERT(runner, strcmp(config->functions[1].name, "create_buffer") == 0);
        CG_TEST_ASSERT(runner, config->functions[1].has_return);
        CG_TEST_ASSERT(runner, config->functions[1].return_behavior == CG_CONTRACT_RETURN_OWNED);
    }
    cg_config_free(config);

    (void)snprintf(path, sizeof(path), "%s/config_invalid.toml", CGUARD_TEST_FIXTURES_DIR);
    cg_config_issue_t *issues = NULL;
    size_t issue_count = 0;
    config = cg_config_parse_file(path, &issues, &issue_count);
    CG_TEST_ASSERT(runner, config == NULL);
    CG_TEST_ASSERT(runner, issue_count == 3);
    if (config == NULL && issue_count == 3) {
        CG_TEST_ASSERT(runner, issues[0].line == 1);
        CG_TEST_ASSERT(runner, issues[1].line == 2);
        CG_TEST_ASSERT(runner, issues[2].line == 5);
    }
    cg_config_issues_free(issues, issue_count);

    (void)snprintf(path, sizeof(path), "%s/config_missing.toml", CGUARD_TEST_FIXTURES_DIR);
    issues = NULL;
    issue_count = 0;
    config = cg_config_parse_file(path, &issues, &issue_count);
    CG_TEST_ASSERT(runner, config == NULL && issue_count == 1);
    if (issue_count == 1) {
        char expected[560];
        (void)snprintf(expected, sizeof(expected), "cannot read file '%s'", path);
        CG_TEST_ASSERT(runner, strcmp(issues[0].message, expected) == 0);
    }
    cg_config_issues_free(issues, issue_count);

    CG_TEST_ASSERT(runner, cg_config_parse_file(NULL, NULL, NULL) == NULL);
    return 0;
}

/* --- Contract registry from the document --- */

static int test_registry_from_config(cg_test_runner_t *runner) {
    /* A NULL document yields no registry. */
    CG_TEST_ASSERT(runner, cg_contract_registry_from_config(NULL) == NULL);

    cg_config_t *config = parse_required_ok(runner, "[functions.release_buffer]\n"
                                                    "parameters = [\n"
                                                    "    { index = 0, behavior = \"consume\" }\n"
                                                    "]\n"
                                                    "\n"
                                                    "[functions.create_buffer]\n"
                                                    "return = \"owned\"\n");
    if (config == NULL) {
        return 1;
    }
    cg_contract_registry_t *registry = cg_contract_registry_from_config(config);
    CG_TEST_ASSERT(runner, registry != NULL);
    if (registry == NULL) {
        cg_config_free(config);
        return 1;
    }
    /* The entries keep the document order. */
    CG_TEST_ASSERT(runner, registry->count == 2);
    CG_TEST_ASSERT(runner, strcmp(registry->contracts[0].name, "release_buffer") == 0);
    CG_TEST_ASSERT(runner, !registry->contracts[0].has_return);
    CG_TEST_ASSERT(runner, registry->contracts[0].parameter_count == 1);
    CG_TEST_ASSERT(runner, registry->contracts[0].parameters[0].index == 0);
    CG_TEST_ASSERT(runner,
                   registry->contracts[0].parameters[0].behavior == CG_CONTRACT_PARAM_CONSUME);
    CG_TEST_ASSERT(runner, strcmp(registry->contracts[1].name, "create_buffer") == 0);
    CG_TEST_ASSERT(runner, registry->contracts[1].has_return);
    CG_TEST_ASSERT(runner, registry->contracts[1].return_behavior == CG_CONTRACT_RETURN_OWNED);
    CG_TEST_ASSERT(runner, registry->contracts[1].parameter_count == 0);
    cg_contract_registry_free(registry);
    cg_config_free(config);

    /* An empty document yields an empty (non-NULL) registry. */
    config = parse_required_ok(runner, "# nothing here\n");
    if (config == NULL) {
        return 1;
    }
    registry = cg_contract_registry_from_config(config);
    CG_TEST_ASSERT(runner, registry != NULL);
    CG_TEST_ASSERT(runner, registry != NULL && registry->count == 0);
    cg_contract_registry_free(registry);
    cg_config_free(config);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};

    CG_TEST_RUN(&runner, test_empty_document);
    CG_TEST_RUN(&runner, test_single_contract);
    CG_TEST_RUN(&runner, test_multiline_parameters_keep_written_order);
    CG_TEST_RUN(&runner, test_comments_and_quoted_names);
    CG_TEST_RUN(&runner, test_crlf_line_endings);
    CG_TEST_RUN(&runner, test_invalid_inputs);
    CG_TEST_RUN(&runner, test_unsupported_table);
    CG_TEST_RUN(&runner, test_table_without_name);
    CG_TEST_RUN(&runner, test_unknown_key);
    CG_TEST_RUN(&runner, test_key_outside_table);
    CG_TEST_RUN(&runner, test_unknown_behavior_and_return);
    CG_TEST_RUN(&runner, test_duplicate_function_and_keys);
    CG_TEST_RUN(&runner, test_parameter_index_rules);
    CG_TEST_RUN(&runner, test_type_errors);
    CG_TEST_RUN(&runner, test_syntax_errors);
    CG_TEST_RUN(&runner, test_nested_recovery_cascades);
    CG_TEST_RUN(&runner, test_issue_accumulation);
    CG_TEST_RUN(&runner, test_file_loader);
    CG_TEST_RUN(&runner, test_registry_from_config);

    (void)printf("unit_config: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}
// NOLINTEND(readability-function-cognitive-complexity)
