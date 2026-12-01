; Modules

(module_declaration
  name: (type_identifier) @name) @definition.module

(module_alias_declaration
  name: (type_identifier) @name) @definition.module

; Classes, algebraic child classes, traits, and types

(class_declaration
  name: (global_type_name
    (type_identifier) @name .)) @definition.class

(child_class
  name: (global_type_name
    (type_identifier) @name .)) @definition.class

(trait_declaration
  name: (global_type_name
    (type_identifier) @name .)) @definition.trait

(type_alias_declaration
  name: (type_identifier) @name) @definition.type

(type_declaration
  name: (type_identifier) @name) @definition.type

; Functions, methods, constants, and constructor fields

(function_declaration
  name: (identifier) @name) @definition.function

(method_declaration
  name: (identifier) @name) @definition.method

(const_declaration
  name: [(identifier) (type_identifier)] @name) @definition.constant

(class_constructor
  (positional_parameters
    (positional_parameter
      name: (identifier) @name) @definition.field))

(class_constructor
  (named_parameters
    (named_parameter
      name: (identifier) @name) @definition.field))

; Function, method, static, and constructor calls

(call_expression
  function: (identifier) @name) @reference.call

(call_expression
  function: (global_identifier
    (identifier) @name)) @reference.call

(call_expression
  function: (member_expression
    property: [(identifier) (type_identifier)] @name)) @reference.call

(call_expression
  function: (scoped_identifier
    name: (identifier) @name)) @reference.call

(call_expression
  function: (type_expression
    (type_identifier) @name)) @reference.call

(call_expression
  function: (generic_expression
    value: (identifier) @name)) @reference.call

(call_expression
  function: (generic_expression
    value: (global_identifier
      (identifier) @name))) @reference.call

(call_expression
  function: (generic_expression
    value: (member_expression
      property: [(identifier) (type_identifier)] @name))) @reference.call

(call_expression
  function: (generic_expression
    value: (scoped_identifier
      name: (identifier) @name))) @reference.call

(call_expression
  function: (generic_expression
    value: (type_expression
      (type_identifier) @name))) @reference.call

(named_call_expression
  function: (identifier) @name) @reference.call

(named_call_expression
  function: (global_identifier
    (identifier) @name)) @reference.call

(named_call_expression
  function: (member_expression
    property: [(identifier) (type_identifier)] @name)) @reference.call

(named_call_expression
  function: (scoped_identifier
    name: (identifier) @name)) @reference.call

(named_call_expression
  function: (type_expression
    (type_identifier) @name)) @reference.call

(named_call_expression
  function: (generic_expression
    value: (identifier) @name)) @reference.call

(named_call_expression
  function: (generic_expression
    value: (member_expression
      property: [(identifier) (type_identifier)] @name))) @reference.call

(named_call_expression
  function: (generic_expression
    value: (scoped_identifier
      name: (identifier) @name))) @reference.call

(named_call_expression
  function: (generic_expression
    value: (type_expression
      (type_identifier) @name))) @reference.call
