%:include <stdio.h>
/* The digraphs of C95 (<: :> <% %> %: %:%:), spelled as written when made a string; '$' and UTF-8 above ASCII
   in identifiers, as gcc and clang have them (8cc test/lex.c, tcc tests2 03_struct.c, 76_dollars_in_identifiers.c,
   83_utf8_in_identifiers.c, chibicc test/unicode.c: "expected expression before '%'", "expected ';' before '$'"). */
%:define CAT(a, b) a %:%: b
%:define STR(a) %:a
int a$b = 3, $c = 4;
struct fred$ <% int größe; %>;
int main(void) <%
    int x<:3:> = <% 1, 2, 3 %>;
    int größe = 5, 数 = 6;
    struct fred$ f = <% 7 %>;
    printf("%d %d %s %s %d %d\n", x<:1:> + x<:2:>, CAT(a$, b) + $c, STR(<:), STR(%:%:), größe + 数, f.größe);
    return x<:0:> % 2 == 1 ? 0 : 1;
%>
