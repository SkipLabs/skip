/**
 * @file Skip grammar for tree-sitter
 * @author SkipLabs
 * @license MIT
 */

/// <reference types="tree-sitter-cli/dsl" />
// @ts-check

const PREC = {
  BINDING: 1,
  LAMBDA: 2,
  RETURN: 3,
  PIPE: 4,
  OR: 5,
  AND: 6,
  EQUALITY: 7,
  RELATIONAL: 8,
  ADDITIVE: 9,
  MULTIPLICATIVE: 10,
  MATCHING: 11,
  UNARY: 12,
  WITH: 13,
  POSTFIX: 14,
  CALL: 15,
  MEMBER: 16,
  TYPE_ARROW: 1,
};

const sep1 = (rule, separator) => seq(rule, repeat(seq(separator, rule)));
const commaSep = (rule) => optional(commaSep1(rule));
const commaSep1 = (rule) => seq(rule, repeat(seq(",", rule)), optional(","));

export default grammar({
  name: "skip",

  extras: ($) => [/\s/, $.line_comment, $.block_comment],

  word: ($) => $.identifier,

  supertypes: ($) => [
    $._declaration,
    $._class_member,
    $._expression,
    $._type,
    $._pattern,
  ],

  conflicts: ($) => [
    [$.class_declaration],
    [$.trait_declaration],
    [$.class_constructor],
    [$.child_class],
    [$.class_body, $.named_parameters],
    [$.global_type_name, $.qualified_type_name],
    [$.global_type_name, $.qualified_type_name, $.qualified_pattern],
    [$.global_type_name],
    [$.expression_sequence],
    [$.lambda_parameter, $._expression],
    [$.positional_lambda_parameters, $.tuple_expression],
    [$.block, $.named_lambda_parameters],
    [$.named_lambda_type_parameters, $.block, $.named_lambda_parameters],
    [$.named_lambda_type_parameters, $.named_lambda_parameters],
    [$._lvalue, $._expression],
    [$._lvalue, $.lambda_parameter],
    [$._lvalue, $._expression, $.lambda_parameter],
    [$.unary_expression, $.binary_expression, $.generic_expression],
    [$.binary_expression, $.generic_expression],
    [$.wildcard_type, $._expression],
    [$.wildcard_type, $.lambda_parameter],
    [$.wildcard_type, $._expression, $.lambda_parameter],
    [$.void_type, $.void_expression],
    [$.never_type, $.never_expression],
    [$.inst_type, $._contextual_keyword],
    [$.tuple_type, $.tuple_expression],
    [$.tuple_type, $.positional_lambda_type_parameter],
    [$._param_name, $.lambda_parameter],
    [$._param_name, $._expression],
    [$._param_name, $._expression, $.lambda_parameter],
    [$._param_name, $._lvalue],
    [$._param_name, $.lambda_parameter, $._lvalue],
    [$.qualified_type_name, $.type_expression],
    [$.qualified_type_name, $.this_expression],
    [$.qualified_type_name, $._expression],
  ],

  rules: {
    source_file: ($) => repeat($._top_level_item),

    _top_level_item: ($) =>
      choice($.module_alias_declaration, $.module_declaration, $._declaration),

    // =========================================================================
    // Modules
    // =========================================================================

    module_alias_declaration: ($) =>
      seq(
        "module",
        "alias",
        field("name", $.type_identifier),
        "=",
        field("target", $.type_identifier),
        ";",
      ),

    module_declaration: ($) =>
      prec.right(
        seq(
          "module",
          field("name", $.type_identifier),
          ";",
          repeat(choice($.module_alias_declaration, $._declaration)),
          optional(seq("module", "end", ";")),
        ),
      ),

    // =========================================================================
    // Declarations
    // =========================================================================

    _declaration: ($) =>
      choice(
        $.class_declaration,
        $.trait_declaration,
        $.function_declaration,
        $.const_declaration,
        $.type_alias_declaration,
      ),

    annotation: ($) =>
      prec.right(
        seq(
          "@",
          field("name", $.identifier),
          optional(field("arguments", $.annotation_arguments)),
        ),
      ),

    annotation_arguments: ($) => seq("(", commaSep($._expression), ")"),

    modifier: ($) =>
      choice(
        "private",
        "protected",
        "native",
        "mutable",
        "readonly",
        "frozen",
        "static",
        "overridable",
        "deferred",
        "final",
        "untracked",
        "async",
        "macro",
        "concurrent",
        "base",
        "open",
        "value",
        "extension",
      ),

    _modifiers: ($) => repeat1(choice($.annotation, $.modifier)),

    // -------------------------------------------------------------------------
    // Global Type Alias: type Foo<T> = Bar<T>;
    // -------------------------------------------------------------------------

    type_alias_declaration: ($) =>
      seq(
        optional($._modifiers),
        "type",
        field("name", seq(optional("."), $.type_identifier)),
        optional(field("type_parameters", $.type_parameters)),
        "=",
        field("type", $._type),
        ";",
      ),

    // -------------------------------------------------------------------------
    // Constant: const foo: Int = 42;
    // -------------------------------------------------------------------------

    const_declaration: ($) =>
      seq(
        optional($._modifiers),
        "const",
        field("name", seq(optional("."), $._const_name)),
        optional(seq(":", field("type", $._type))),
        optional(
          choice(
            seq("=", field("value", $._expression)),
            seq("from", field("from", $.qualified_type_name)),
          ),
        ),
        ";",
      ),

    _const_name: ($) => choice($.identifier, $.type_identifier),

    // -------------------------------------------------------------------------
    // Class & Trait Declarations
    // -------------------------------------------------------------------------

    class_declaration: ($) =>
      seq(
        optional($._modifiers),
        "class",
        field("name", $.global_type_name),
        optional(field("type_parameters", $.type_parameters)),
        optional(field("constructor", $.class_constructor)),
        repeat(choice($.extends_clause, $.uses_clause)),
        optional(field("body", $.class_body)),
      ),

    trait_declaration: ($) =>
      seq(
        optional($._modifiers),
        "trait",
        field("name", $.global_type_name),
        optional(field("type_parameters", $.type_parameters)),
        optional(field("constructor", $.class_constructor)),
        repeat(choice($.extends_clause, $.uses_clause)),
        optional(field("body", $.class_body)),
      ),

    global_type_name: ($) => seq(optional("."), sep1($.type_identifier, ".")),

    class_constructor: ($) =>
      seq(
        repeat(choice("private", "protected", "final")),
        choice(
          seq($.positional_parameters, optional($.named_parameters)),
          seq($.named_parameters, optional($.positional_parameters)),
        ),
      ),

    extends_clause: ($) =>
      seq("extends", commaSep1($.conditional_class_specifier)),

    uses_clause: ($) => seq("uses", commaSep1($.conditional_class_specifier)),

    conditional_class_specifier: ($) =>
      seq($.qualified_type_name, optional($.when_clauses)),

    class_body: ($) => seq("{", repeat($._class_member), "}"),

    _class_member: ($) =>
      choice(
        $.children_declaration,
        $.method_declaration,
        $.const_declaration,
        $.type_declaration,
      ),

    // -------------------------------------------------------------------------
    // Children (Algebraic subclasses)
    // -------------------------------------------------------------------------

    children_declaration: ($) =>
      seq(
        optional($._modifiers),
        "children",
        "=",
        optional("|"),
        sep1($.child_class, "|"),
      ),

    child_class: ($) =>
      seq(
        optional($._modifiers),
        field("name", $.global_type_name),
        optional(field("constructor", $.class_constructor)),
        repeat(choice($.extends_clause, $.uses_clause)),
      ),

    // -------------------------------------------------------------------------
    // Type Constant (inside class/trait)
    // -------------------------------------------------------------------------

    type_declaration: ($) =>
      seq(
        optional($._modifiers),
        "type",
        field("name", $.type_identifier),
        optional(seq(":", field("constraint", $.type_constraint))),
        optional(
          choice(
            seq("=", field("type", $._type)),
            seq("default", field("default", $._type)),
            seq("from", field("from", $.qualified_type_name)),
          ),
        ),
        ";",
      ),

    // -------------------------------------------------------------------------
    // Functions & Methods
    // -------------------------------------------------------------------------

    function_declaration: ($) =>
      seq(
        optional($._modifiers),
        "fun",
        field("name", seq(optional("."), $._function_name)),
        optional(field("type_parameters", $.type_parameters)),
        optional(field("when_clauses", $.when_clauses)),
        field("parameters", $.parameters),
        optional(field("when_clauses", $.when_clauses)),
        ":",
        field("return_type", $._type),
        field("body", $._function_body),
      ),

    method_declaration: ($) =>
      choice(
        seq(
          optional($._modifiers),
          "fun",
          field("name", $._method_name),
          "from",
          field("from", $.qualified_type_name),
          ";",
        ),
        seq(
          optional($._modifiers),
          "fun",
          field("name", $._method_name),
          optional(field("type_parameters", $.type_parameters)),
          optional(field("when_clauses", $.when_clauses)),
          field("parameters", $.parameters),
          optional(field("when_clauses", $.when_clauses)),
          ":",
          field("return_type", $._type),
          field("body", $._method_body),
        ),
      ),

    _function_name: ($) =>
      choice(
        $.identifier,
        alias($._contextual_keyword, $.identifier),
        $.macro_identifier,
      ),

    _method_name: ($) =>
      choice(
        $.identifier,
        alias($._contextual_keyword, $.identifier),
        $.macro_identifier,
        $.operator_name,
      ),

    operator_name: ($) =>
      choice("+", "-", "*", "/", "%", "==", "!=", "<", "<=", ">", ">=", "!"),

    _function_body: ($) => choice(";", $.block),

    _method_body: ($) =>
      choice(
        ";",
        seq("from", field("from", $.qualified_type_name), ";"),
        $.block,
        $.pattern_branch_list,
      ),

    // -------------------------------------------------------------------------
    // Type Parameters & When Clauses
    // -------------------------------------------------------------------------

    type_parameters: ($) => seq("<", commaSep1($.type_parameter), ">"),

    type_parameter: ($) =>
      seq(
        optional(field("variance", choice("+", "-"))),
        field("name", $.type_identifier),
        optional(seq(":", field("constraint", $.type_constraint))),
      ),

    type_constraint: ($) =>
      sep1(
        choice("frozen", "mutable", "readonly", "nonNullable", $._type),
        "&",
      ),

    when_clauses: ($) => seq("[", commaSep1($.when_clause), "]"),

    when_clause: ($) =>
      seq(
        field("type", $._type),
        choice(
          seq(":", field("constraint", $.type_constraint)),
          seq("=", field("value", $._type)),
        ),
      ),

    // -------------------------------------------------------------------------
    // Parameters
    // -------------------------------------------------------------------------

    parameters: ($) =>
      choice(
        seq($.positional_parameters, optional($.named_parameters)),
        seq($.named_parameters, optional($.positional_parameters)),
      ),

    positional_parameters: ($) =>
      seq("(", commaSep($.positional_parameter), ")"),

    positional_parameter: ($) =>
      seq(
        optional($._modifiers),
        optional(seq(field("name", $._param_name), ":")),
        field("type", $._type),
        optional(seq("=", field("default", $._expression))),
      ),

    named_parameters: ($) => seq("{", commaSep($.named_parameter), "}"),

    named_parameter: ($) =>
      seq(
        optional($._modifiers),
        field("name", $._param_name),
        optional(seq(":", field("type", $._type))),
        optional(seq("=", field("default", $._expression))),
      ),

    _param_name: ($) =>
      choice(
        $.identifier,
        alias($._contextual_keyword, $.identifier),
        $.macro_identifier,
        "_",
      ),

    // =========================================================================
    // Types
    // =========================================================================

    _type: ($) =>
      choice(
        $.void_type,
        $.never_type,
        $.inst_type,
        $.wildcard_type,
        $.mutable_type,
        $.readonly_type,
        $.option_type,
        $.awaitable_type,
        $.qualified_type_name,
        $.tuple_type,
        $.function_type,
      ),

    void_type: ($) => "void",
    never_type: ($) => "never",
    inst_type: ($) => "inst",
    wildcard_type: ($) => "_",

    mutable_type: ($) => prec.right(2, seq("mutable", $._type)),
    readonly_type: ($) => prec.right(2, seq("readonly", $._type)),
    option_type: ($) => prec.right(3, seq("?", $._type)),
    awaitable_type: ($) => prec.right(3, seq("^", $._type)),

    qualified_type_name: ($) =>
      prec.right(
        seq(
          choice(
            seq(optional("."), sep1($.type_identifier, ".")),
            "this",
            $.macro_type_identifier,
          ),
          repeat(seq("::", choice($.type_identifier, $.macro_type_identifier))),
          optional(field("type_arguments", $.type_arguments)),
        ),
      ),

    type_arguments: ($) => seq("<", commaSep1($._type), ">"),

    tuple_type: ($) => seq("(", commaSep($._type), ")"),

    function_type: ($) =>
      prec.right(
        PREC.TYPE_ARROW,
        seq(
          optional("untracked"),
          choice(
            seq(
              "(",
              commaSep($.positional_lambda_type_parameter),
              ")",
              optional($.named_lambda_type_parameters),
            ),
            seq(
              $.named_lambda_type_parameters,
              optional(
                seq("(", commaSep($.positional_lambda_type_parameter), ")"),
              ),
            ),
            $._type,
          ),
          choice("->", "~>"),
          field("return_type", $._type),
        ),
      ),

    positional_lambda_type_parameter: ($) =>
      seq(
        optional(seq(field("name", $._param_name), ":")),
        field("type", $._type),
      ),

    named_lambda_type_parameters: ($) =>
      seq(
        "{",
        commaSep(
          seq(field("name", $._param_name), ":", field("type", $._type)),
        ),
        "}",
      ),

    // =========================================================================
    // Expressions
    // =========================================================================

    block: ($) => seq("{", optional($.expression_sequence), "}"),

    expression_sequence: ($) =>
      seq($._sequence_item, repeat(seq(";", $._sequence_item)), optional(";")),

    _sequence_item: ($) =>
      choice($.binding_expression, $.compound_binding, $._expression),

    binding_expression: ($) =>
      prec.right(
        PREC.BINDING,
        seq(
          field("left", $._lvalue),
          optional(seq(":", field("type", $._type))),
          choice("=", "=."),
          field("right", $._expression),
        ),
      ),

    compound_binding: ($) =>
      prec.right(
        PREC.BINDING,
        seq(
          field(
            "left",
            choice($.tuple_binding_pattern, $.class_binding_pattern),
          ),
          optional(seq(":", field("type", $._type))),
          "=",
          field("right", $._expression),
        ),
      ),

    tuple_binding_pattern: ($) => seq("(", commaSep1($._binding_pattern), ")"),

    class_binding_pattern: ($) =>
      seq(
        field("type", $.qualified_type_name),
        choice(
          seq("(", commaSep($._binding_pattern), ")"),
          seq("{", commaSep($.named_binding_pattern), "}"),
        ),
      ),

    named_binding_pattern: ($) =>
      seq(
        field("name", choice($.identifier, $._contextual_keyword)),
        optional(seq("=>", field("pattern", $._binding_pattern))),
      ),

    _binding_pattern: ($) =>
      choice(
        seq($._lvalue, optional(seq(":", $._type))),
        $.tuple_binding_pattern,
        $.class_binding_pattern,
      ),

    _lvalue: ($) =>
      choice(
        seq(
          "!",
          choice(
            $.this_expression,
            $.identifier,
            $._contextual_keyword,
            $.macro_identifier,
            $.member_expression,
            $.index_expression,
            $.collection_expression,
            $.bang_member_expression,
          ),
        ),
        $.identifier,
        $._contextual_keyword,
        $.macro_identifier,
        "_",
        $.member_expression,
        $.index_expression,
        $.collection_expression,
        $.bang_member_expression,
      ),

    _expression: ($) =>
      choice(
        $.block,
        $.if_expression,
        $.match_expression,
        $.try_expression,
        $.while_expression,
        $.do_while_expression,
        $.loop_expression,
        $.for_expression,
        $.return_expression,
        $.break_expression,
        $.continue_expression,
        $.never_expression,
        $.throw_expression,
        $.yield_expression,
        $.async_expression,
        $.concurrent_expression,
        $.foreach_field_macro,
        $.foreach_function_macro,
        $.foreach_concrete_child_macro,
        $.log_macro,
        $.env_macro,
        $.lambda_expression,
        $.binary_expression,
        $.unary_expression,
        $.with_expression,
        $.is_expression,
        $.as_expression,
        $.call_expression,
        $.named_call_expression,
        $.collection_expression,
        $.generic_expression,
        $.index_expression,
        $.postfix_question_expression,
        $.class_expression,
        $.member_expression,
        $.bang_member_expression,
        $.scoped_identifier,
        $.global_identifier,
        $.type_expression,
        $.parenthesized_expression,
        $.tuple_expression,
        $.literal,
        $.this_expression,
        $.static_expression,
        $.void_expression,
        $.identifier,
        $._contextual_keyword,
        $.macro_identifier,
        $.macro_type_identifier,
        "_",
      ),

    // -------------------------------------------------------------------------
    // Control Flow
    // -------------------------------------------------------------------------

    if_expression: ($) =>
      prec.right(
        seq(
          "if",
          "(",
          field("condition", $._expression),
          ")",
          field("consequence", $._sequence_item),
          optional(seq("else", field("alternative", $._sequence_item))),
        ),
      ),

    match_expression: ($) =>
      prec(
        PREC.POSTFIX,
        seq(
          field("value", $._expression),
          "match",
          field("body", $.pattern_branch_block),
        ),
      ),

    pattern_branch_block: ($) => seq("{", optional($.pattern_branch_list), "}"),

    pattern_branch_list: ($) => seq(optional("|"), sep1($.pattern_branch, "|")),

    pattern_branch: ($) =>
      seq(
        field("pattern", $._pattern),
        optional(seq("if", "(", field("guard", $._expression), ")")),
        "->",
        field("body", $.expression_sequence),
      ),

    try_expression: ($) =>
      prec.right(
        seq(
          "try",
          field("body", $._expression),
          optional(seq("catch", field("catch", $.pattern_branch_block))),
          optional(seq("finally", field("finally", $.block))),
        ),
      ),

    while_expression: ($) =>
      prec.right(
        seq(
          "while",
          "(",
          field("condition", $._expression),
          ")",
          field("body", $._sequence_item),
          optional(seq("else", field("else_body", $._sequence_item))),
        ),
      ),

    do_while_expression: ($) =>
      prec.right(
        seq(
          "do",
          field("body", $._sequence_item),
          "while",
          "(",
          field("condition", $._expression),
          ")",
          optional(seq("else", field("else_body", $._sequence_item))),
        ),
      ),

    loop_expression: ($) =>
      prec.right(seq("loop", field("body", $._sequence_item))),

    for_expression: ($) =>
      prec.right(
        seq(
          "for",
          "(",
          field("binding", $.for_binding),
          "in",
          field("iterable", $._expression),
          ")",
          field("body", $._sequence_item),
          optional(seq("else", field("else_body", $._sequence_item))),
        ),
      ),

    for_binding: ($) =>
      choice(
        seq(field("key", $._pattern), "=>", field("value", $._pattern)),
        $._pattern,
      ),

    return_expression: ($) =>
      prec.right(PREC.RETURN, seq("return", optional($._expression))),

    break_expression: ($) =>
      prec.right(PREC.RETURN, seq("break", optional($._expression))),

    continue_expression: ($) => "continue",

    never_expression: ($) => "never",

    throw_expression: ($) =>
      prec.right(PREC.RETURN, seq("throw", $._expression)),

    yield_expression: ($) =>
      choice(
        prec(PREC.RETURN + 1, seq("yield", "break")),
        prec.right(PREC.RETURN, seq("yield", "*", $._expression)),
        prec.right(PREC.RETURN, seq("yield", $._expression)),
      ),

    async_expression: ($) => seq("async", $.block),

    concurrent_expression: ($) => seq("concurrent", $.block),

    // -------------------------------------------------------------------------
    // Macros
    // -------------------------------------------------------------------------

    foreach_field_macro: ($) =>
      seq(
        "#forEachField",
        "(",
        commaSep1(choice($.macro_identifier, $.identifier)),
        ")",
        field("body", $._sequence_item),
      ),

    foreach_function_macro: ($) =>
      seq(
        "#forEachFunction",
        "(",
        $.annotation,
        ",",
        commaSep1(choice($.macro_identifier, $.identifier)),
        ")",
        field("body", $._sequence_item),
      ),

    foreach_concrete_child_macro: ($) =>
      seq(
        "#forEachConcreteChild",
        "(",
        field("base", $.qualified_type_name),
        ",",
        $.macro_type_identifier,
        optional(seq(",", $.macro_identifier)),
        ")",
        field("body", $._sequence_item),
      ),

    log_macro: ($) => seq("#log", "(", commaSep($._expression), ")"),

    env_macro: ($) => seq("#env", "(", commaSep($._expression), ")"),

    // -------------------------------------------------------------------------
    // Lambdas
    // -------------------------------------------------------------------------

    lambda_expression: ($) =>
      prec.right(
        PREC.LAMBDA,
        seq(
          optional("untracked"),
          field(
            "parameters",
            choice(
              $.lambda_parameter,
              seq(
                $.positional_lambda_parameters,
                optional($.named_lambda_parameters),
              ),
              seq(
                $.named_lambda_parameters,
                optional($.positional_lambda_parameters),
              ),
            ),
          ),
          choice("->", "~>"),
          field("body", $._sequence_item),
        ),
      ),

    lambda_parameter: ($) =>
      seq(
        field(
          "name",
          choice($.identifier, alias($._contextual_keyword, $.identifier), "_"),
        ),
        optional(seq(":", field("type", $._type))),
      ),

    positional_lambda_parameters: ($) =>
      seq("(", commaSep($.lambda_parameter), ")"),

    named_lambda_parameters: ($) => seq("{", commaSep($.lambda_parameter), "}"),

    // -------------------------------------------------------------------------
    // Operators & Postfix Expressions
    // -------------------------------------------------------------------------

    unary_expression: ($) =>
      prec.right(
        PREC.UNARY,
        seq(
          field("operator", choice("-", "!", "mutable", "readonly", "await")),
          field("operand", $._expression),
        ),
      ),

    binary_expression: ($) => {
      const table = [
        [PREC.PIPE, "|>"],
        [PREC.OR, "||"],
        [PREC.AND, "&&"],
        [PREC.EQUALITY, choice("==", "!=")],
        [PREC.RELATIONAL, choice("<", "<=", ">", ">=")],
        [PREC.ADDITIVE, choice("+", "-")],
        [PREC.MULTIPLICATIVE, choice("*", "/", "%")],
      ];
      return choice(
        ...table.map(([precedence, operator]) =>
          prec.left(
            precedence,
            seq(
              field("left", $._expression),
              field("operator", operator),
              field("right", $._expression),
            ),
          ),
        ),
      );
    },

    with_expression: ($) =>
      prec.left(
        PREC.WITH,
        seq(
          field("value", $._expression),
          "with",
          field("updates", $.named_arguments),
        ),
      ),

    is_expression: ($) =>
      prec.left(
        PREC.MATCHING,
        seq(field("value", $._expression), "is", field("pattern", $._pattern)),
      ),

    as_expression: ($) =>
      prec.left(
        PREC.MATCHING,
        seq(field("value", $._expression), "as", field("pattern", $._pattern)),
      ),

    generic_expression: ($) =>
      prec(
        PREC.CALL,
        seq(
          field("value", $._expression),
          field("type_arguments", $.type_arguments),
        ),
      ),

    call_expression: ($) =>
      prec(
        PREC.CALL,
        seq(field("function", $._expression), field("arguments", $.arguments)),
      ),

    arguments: ($) => seq("(", commaSep($._expression), ")"),

    named_call_expression: ($) =>
      prec(
        PREC.CALL,
        seq(
          field("function", $._expression),
          field("arguments", $.named_arguments),
        ),
      ),

    named_arguments: ($) => seq("{", commaSep($.named_argument), "}"),

    named_argument: ($) =>
      seq(
        field(
          "name",
          choice(
            $.identifier,
            alias($._contextual_keyword, $.identifier),
            $.macro_identifier,
          ),
        ),
        optional(seq("=>", field("value", $._expression))),
      ),

    collection_expression: ($) =>
      prec(
        PREC.CALL,
        seq(
          field("type", $._expression),
          "[",
          commaSep($.collection_element),
          "]",
        ),
      ),

    collection_element: ($) =>
      choice(
        seq(field("key", $._expression), "=>", field("value", $._expression)),
        $._expression,
      ),

    index_expression: ($) =>
      prec(
        PREC.CALL,
        seq(field("object", $._expression), "![", commaSep($._expression), "]"),
      ),

    postfix_question_expression: ($) =>
      prec(PREC.POSTFIX, seq(field("operand", $._expression), "?")),

    class_expression: ($) =>
      seq("class", "(", field("operand", $._expression), ")"),

    global_identifier: ($) =>
      seq(
        ".",
        choice($.identifier, alias($._contextual_keyword, $.identifier)),
      ),

    member_expression: ($) =>
      prec(
        PREC.MEMBER,
        seq(
          field("object", $._expression),
          ".",
          field(
            "property",
            choice(
              $.identifier,
              alias($._contextual_keyword, $.identifier),
              $.type_identifier,
              $.macro_identifier,
            ),
          ),
        ),
      ),

    bang_member_expression: ($) =>
      prec(
        PREC.MEMBER,
        seq(
          field("object", $._expression),
          ".!",
          field(
            "property",
            choice(
              $.identifier,
              alias($._contextual_keyword, $.identifier),
              $.macro_identifier,
            ),
          ),
        ),
      ),

    scoped_identifier: ($) =>
      prec(
        PREC.MEMBER,
        seq(
          field("scope", $._expression),
          "::",
          field(
            "name",
            choice(
              $.identifier,
              alias($._contextual_keyword, $.identifier),
              $.type_identifier,
              $.macro_identifier,
            ),
          ),
        ),
      ),

    type_expression: ($) =>
      choice($.type_identifier, seq(".", $.type_identifier)),

    parenthesized_expression: ($) =>
      seq("(", $._expression, optional(seq(":", field("type", $._type))), ")"),

    tuple_expression: ($) =>
      seq(
        "(",
        choice(seq($._expression, ",", commaSep($._expression)), seq()),
        ")",
      ),

    this_expression: ($) => "this",
    static_expression: ($) => "static",
    void_expression: ($) => "void",

    // =========================================================================
    // Patterns
    // =========================================================================

    _pattern: ($) =>
      choice(
        $.or_pattern,
        $.as_pattern,
        $.typed_pattern,
        $.qualified_pattern,
        $.tuple_pattern,
        $.class_pattern,
        $.const_pattern,
        $.literal_pattern,
        $.negative_literal_pattern,
        $.void_pattern,
        $.name_pattern,
      ),

    or_pattern: ($) => prec.left(1, seq($._pattern, "|", $._pattern)),

    as_pattern: ($) =>
      prec.right(
        4,
        seq(
          field("name", choice($.identifier, $._contextual_keyword, "_")),
          "@",
          field("pattern", $._pattern),
        ),
      ),

    typed_pattern: ($) =>
      prec(
        2,
        seq(
          field(
            "pattern",
            choice($.name_pattern, $.as_pattern, $.class_pattern),
          ),
          ":",
          field("type", $._type),
        ),
      ),

    qualified_pattern: ($) =>
      seq(
        field("module", $.type_identifier),
        ".",
        field("pattern", $.tuple_pattern),
      ),

    tuple_pattern: ($) => seq("(", commaSep($._pattern), ")"),

    class_pattern: ($) =>
      prec.right(
        3,
        seq(
          field("type", $.qualified_type_name),
          choice(
            seq(
              choice($.positional_arguments_pattern, seq("(", ")")),
              optional(choice($.named_arguments_pattern, seq("{", "}"))),
            ),
            seq(
              choice($.named_arguments_pattern, seq("{", "}")),
              optional(choice($.positional_arguments_pattern, seq("(", ")"))),
            ),
            "_",
          ),
        ),
      ),

    positional_arguments_pattern: ($) => seq("(", commaSep1($._pattern), ")"),

    named_arguments_pattern: ($) =>
      seq("{", commaSep1($.named_argument_pattern), "}"),

    named_argument_pattern: ($) =>
      seq(
        field("name", choice($.identifier, $._contextual_keyword)),
        optional(seq("=>", field("pattern", $._pattern))),
      ),

    const_pattern: ($) =>
      prec.right(
        2,
        choice(
          seq(
            choice($.global_type_name, "this", $.macro_type_identifier),
            "::",
            choice($.type_identifier, $.identifier, $._contextual_keyword),
          ),
          seq(
            $.global_type_name,
            ".",
            choice($.identifier, $._contextual_keyword),
          ),
          $.global_type_name,
        ),
      ),

    literal_pattern: ($) => $.literal,

    negative_literal_pattern: ($) =>
      seq("-", choice($.integer_literal, $.float_literal)),

    void_pattern: ($) => "void",

    name_pattern: ($) => choice($.identifier, $._contextual_keyword, "_"),

    // =========================================================================
    // Literals & Tokens
    // =========================================================================

    literal: ($) =>
      choice(
        $.integer_literal,
        $.float_literal,
        $.char_literal,
        $.string_literal,
        $.template_literal,
        $.boolean_literal,
      ),

    boolean_literal: ($) => choice("true", "false"),

    integer_literal: ($) =>
      token(choice(/0[xX][0-9a-fA-F]+/, /0[oO][0-7]+/, /[0-9]+/)),

    float_literal: ($) =>
      token(
        choice(/[0-9]+\.[0-9]+([eE][+-]?[0-9]+)?/, /[0-9]+[eE][+-]?[0-9]+/),
      ),

    char_literal: ($) =>
      token(
        seq(
          "'",
          choice(
            /[^'\\\n]/,
            seq(
              "\\",
              choice(
                /[abefnrtv\\'"0]/,
                /x[0-9a-fA-F]{2}/,
                /u[0-9a-fA-F]{4}/,
                /U[0-9a-fA-F]{8}/,
              ),
            ),
          ),
          "'",
        ),
      ),

    string_literal: ($) =>
      seq('"', repeat(choice($.string_content, $.escape_sequence)), '"'),

    string_content: ($) => token.immediate(prec(1, /[^"\\\n]+/)),

    template_literal: ($) =>
      seq(
        "`",
        repeat(
          choice(
            $.template_content,
            $.escape_sequence,
            $.template_substitution,
          ),
        ),
        token.immediate("`"),
      ),

    template_content: ($) =>
      choice(token.immediate(prec(1, /[^`\\$]+/)), token.immediate("$")),

    template_substitution: ($) =>
      seq(token.immediate("${"), $.expression_sequence, "}"),

    escape_sequence: ($) =>
      token.immediate(
        seq(
          "\\",
          choice(
            /[abefnrtv\\'"0${`]/,
            /x[0-9a-fA-F]{2}/,
            /u[0-9a-fA-F]{4}/,
            /U[0-9a-fA-F]{8}/,
          ),
        ),
      ),

    // Contextual keywords that can also appear as ordinary identifiers
    _contextual_keyword: ($) =>
      choice(
        "alias",
        "base",
        "default",
        "end",
        "extension",
        "finally",
        "from",
        "inst",
        "is",
        "match",
        "open",
        "type",
        "value",
        "when",
        "with",
      ),

    type_identifier: ($) => /[A-Z][a-zA-Z0-9_]*/,
    identifier: ($) => /[a-z_][a-zA-Z0-9_]*/,
    macro_type_identifier: ($) => /#[A-Z][a-zA-Z0-9_]*/,
    macro_identifier: ($) => /#[a-z_][a-zA-Z0-9_]*/,

    line_comment: ($) => token(seq("//", /[^\n]*/)),
    block_comment: ($) => token(seq("/*", /[^*]*\*+([^/*][^*]*\*+)*/, "/")),
  },
});
