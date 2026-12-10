// The engine's syntax tree: what the parser makes from source and the compiler reads. Node kinds are named after
// ESTree's, so the tree can be checked against a reference parser node kind by node kind.
#ifndef VEX_SYNTAX_H
#define VEX_SYNTAX_H

#include <stddef.h>
#include <stdint.h>

#define NODE_KINDS(X) \
  X(Program) X(Identifier) X(PrivateIdentifier) X(Literal) X(TemplateLiteral) X(TemplateElement) \
  X(TaggedTemplateExpression) X(ThisExpression) X(Super) X(ArrayExpression) X(ObjectExpression) X(Property) \
  X(SpreadElement) X(FunctionExpression) X(FunctionDeclaration) X(ArrowFunctionExpression) X(ClassDeclaration) \
  X(ClassExpression) X(ClassBody) X(MethodDefinition) X(PropertyDefinition) X(StaticBlock) X(UnaryExpression) \
  X(UpdateExpression) X(BinaryExpression) X(LogicalExpression) X(AssignmentExpression) X(ConditionalExpression) \
  X(CallExpression) X(NewExpression) X(MemberExpression) X(ChainExpression) X(SequenceExpression) \
  X(YieldExpression) X(AwaitExpression) X(ImportExpression) X(MetaProperty) X(ObjectPattern) X(ArrayPattern) \
  X(AssignmentPattern) X(RestElement) X(ExpressionStatement) X(BlockStatement) X(EmptyStatement) \
  X(DebuggerStatement) X(WithStatement) X(ReturnStatement) X(LabeledStatement) X(BreakStatement) \
  X(ContinueStatement) X(IfStatement) X(SwitchStatement) X(SwitchCase) X(ThrowStatement) X(TryStatement) \
  X(CatchClause) X(WhileStatement) X(DoWhileStatement) X(ForStatement) X(ForInStatement) X(ForOfStatement) \
  X(VariableDeclaration) X(VariableDeclarator) X(ImportDeclaration) X(ImportSpecifier) X(ImportDefaultSpecifier) \
  X(ImportNamespaceSpecifier) X(ImportAttribute) X(ExportNamedDeclaration) X(ExportSpecifier) \
  X(ExportDefaultDeclaration) X(ExportAllDeclaration)

typedef enum {
#define NODE_KIND(name) N_##name,
  NODE_KINDS(NODE_KIND)
#undef NODE_KIND
  N_COUNT
} node_kind;

extern const char *const node_kind_names[N_COUNT];

// A literal's kind, in a Literal's `op`.
enum { LIT_STRING, LIT_NUMBER, LIT_BIGINT, LIT_REGEX, LIT_NULL, LIT_TRUE, LIT_FALSE };
// A declaration's kind, in a VariableDeclaration's `op`.
enum { DECL_VAR, DECL_LET, DECL_CONST };
// A property's or a method's kind, in `op`.
enum { PROP_INIT, PROP_GET, PROP_SET, PROP_METHOD, PROP_CONSTRUCTOR };

enum {
  F_ASYNC = 1 << 0,      // functions
  F_GENERATOR = 1 << 1,  // functions
  F_EXPRESSION = 1 << 2, // an arrow whose body is an expression
  F_COMPUTED = 1 << 3,   // properties, members, methods, fields
  F_STATIC = 1 << 4,     // class members
  F_SHORTHAND = 1 << 5,  // properties
  F_OPTIONAL = 1 << 6,   // a member or call after ?.
  F_PREFIX = 1 << 7,     // update expressions
  F_DELEGATE = 1 << 8,   // yield*
  F_AWAIT = 1 << 9,      // for await
  F_MODULE = 1 << 10,    // a program that is a module
  F_STRICT = 1 << 11,    // a function or program in strict code
  F_COVER = 1 << 12,     // {a = 1} in an object literal: valid only once it becomes a pattern
  F_BAD_ESCAPE = 1 << 13 // a template element whose cooked value is undefined
};

typedef struct { const char *p; uint32_t n; } span;     // UTF-8, as written or decoded
typedef struct { uint16_t *p; uint32_t n; } units;      // UTF-16, a string's value

typedef struct node node;
typedef struct { node **items; uint32_t count; } node_list;

struct node {
  uint8_t kind;
  uint8_t op;          // the literal, declaration or property kind, or the operator's token
  uint16_t flags;
  uint32_t start, end; // byte offsets in the source
  uint32_t line, column;
  node *a, *b, *c, *d;
  node_list list, list2;
  span name;           // identifiers, regex patterns, template raw text, BigInt digits
  span extra;          // regex flags
  units text;          // string values, template cooked values
  double number;
  void *scope;         // the compiler's: the scope this node opens
};

// Every node and string of one parse lives in one arena, freed at once.
typedef struct arena_block arena_block;
typedef struct { arena_block *head; } arena;
void *arena_alloc(arena *a, size_t size);
void arena_free(arena *a);

typedef struct {
  node *program;      // NULL when the source does not parse
  char message[256];  // why, when it does not
  uint32_t line, column;
} parse_result;

// Parses UTF-8 source as a module or as a classic script. The tree lives in `a`.
parse_result parse_source(arena *a, const char *source, size_t length, int module);

#endif
