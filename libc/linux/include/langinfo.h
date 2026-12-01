#ifndef _LANGINFO_H
#define _LANGINFO_H
/* nl_langinfo (src/wide.c): CODESET only ("UTF-8"); every other item is "" */
typedef int nl_item;
#define CODESET 14
char *nl_langinfo(nl_item item);
#endif
