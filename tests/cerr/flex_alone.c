// ok
/* a flexible array member as a structure's only member: a constraint in C23, accepted by gcc and clang without -pedantic */
struct s { int d[]; };
