; Comments

(line_comment) @comment
(block_comment) @comment

; Literals

(integer_literal) @number
(float_literal) @number
(char_literal) @string
(string_literal) @string
(template_literal) @string
(escape_sequence) @escape
(boolean_literal) @constant.builtin

; Macros

[
  "#forEachField"
  "#forEachFunction"
  "#forEachConcreteChild"
  "#log"
  "#env"
] @function.macro

(macro_identifier) @function.macro
(macro_type_identifier) @type

; Types (general rule first so more specific captures below override it)

(void_type) @type.builtin
(never_type) @type.builtin
(inst_type) @type.builtin
(type_identifier) @type

; Modules

(module_declaration
  name: (type_identifier) @module)

(module_alias_declaration
  name: (type_identifier) @module
  target: (type_identifier) @module)

(qualified_pattern
  module: (type_identifier) @module)

; Declarations

(class_declaration
  name: (global_type_name
    (type_identifier) @type))

(child_class
  name: (global_type_name
    (type_identifier) @type))

(trait_declaration
  name: (global_type_name
    (type_identifier) @type))

(type_alias_declaration
  name: (type_identifier) @type)

(type_declaration
  name: (type_identifier) @type)

(function_declaration
  name: (identifier) @function)

(method_declaration
  name: (identifier) @function.method)

(method_declaration
  name: (operator_name) @function.method)

(const_declaration
  name: [(identifier) (type_identifier)] @constant)

(type_parameter
  name: (type_identifier) @type.parameter)

(positional_parameter
  name: (identifier) @variable.parameter)

(named_parameter
  name: (identifier) @variable.parameter)

(lambda_parameter
  name: (identifier) @variable.parameter)

; Calls

(call_expression
  function: (identifier) @function.call)

(call_expression
  function: (global_identifier
    (identifier) @function.call))

(call_expression
  function: (member_expression
    property: (identifier) @function.method.call))

(call_expression
  function: (scoped_identifier
    name: (identifier) @function.call))

(named_call_expression
  function: (identifier) @function.call)

(named_call_expression
  function: (member_expression
    property: (identifier) @function.method.call))

(named_call_expression
  function: (scoped_identifier
    name: (identifier) @function.call))

; Member access

(member_expression
  property: (identifier) @property)

(bang_member_expression
  property: (identifier) @property)

(named_argument
  name: (identifier) @property)

(named_argument_pattern
  name: (identifier) @property)

; Language variables

(this_expression) @variable.builtin
(static_expression) @variable.builtin
(void_expression) @constant.builtin

; Keywords and modifiers

(modifier) @keyword

[
  "module"
  "alias"
  "end"
  "class"
  "trait"
  "type"
  "const"
  "fun"
  "children"
  "extends"
  "uses"
  "from"
  "default"
  "as"
  "is"
  "with"
  "in"
  "await"
  "async"
  "concurrent"
  "mutable"
  "readonly"
  "frozen"
  "nonNullable"
  "untracked"
  "private"
  "protected"
  "final"
] @keyword

(continue_expression) @keyword.control
(never_expression) @keyword.control

[
  "if"
  "else"
  "match"
  "for"
  "while"
  "do"
  "loop"
  "try"
  "catch"
  "finally"
  "return"
  "break"
  "throw"
  "yield"
] @keyword.control

; Operators

[
  "+"
  "-"
  "*"
  "/"
  "%"
  "=="
  "!="
  "<"
  "<="
  ">"
  ">="
  "&&"
  "||"
  "!"
  "|>"
  "="
  "=."
  "->"
  "~>"
  "=>"
  "|"
  "&"
  "?"
  "^"
  "@"
] @operator

; Annotations (after "@" @operator so annotation "@" captures as @attribute)

(annotation
  "@" @attribute
  name: (identifier) @attribute)

; Punctuation

[
  "("
  ")"
  "{"
  "}"
  "["
  "]"
  "!["
] @punctuation.bracket

[
  ","
  ";"
  ":"
  "::"
  "."
  ".!"
] @punctuation.delimiter

(template_substitution
  "${" @punctuation.special
  "}" @punctuation.special)
