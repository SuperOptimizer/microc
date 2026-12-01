/* dlopen, dlsym, dlclose, dlerror, dladdr, dl_iterate_phdr: an object is loaded once however often it is asked
   for, its constructors run once, and it goes (destructors run) with the last dlclose; RTLD_NOLOAD, RTLD_GLOBAL,
   RTLD_LOCAL, RTLD_NODELETE, RTLD_DEFAULT, RTLD_NEXT. dl_two needs dl_one. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <stdio.h>
#include <string.h>

int events; /* the objects count their constructors and destructors here */
int main_fn(void) { return 1234; }
int shadowed(void) { return 1; }

static int count_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    int *n = data;
    (void)size;
    if (strstr(info->dlpi_name, "dl_one") || strstr(info->dlpi_name, "dl_two"))
        ++*n;
    return 0;
}

static int loaded(void)
{
    int n = 0;
    dl_iterate_phdr(count_cb, &n);
    return n;
}

int main(void)
{
    void *one, *one2, *two, *self;
    int (*f)(void);
    int *state;
    Dl_info info;

    one = dlopen(DL_ONE, RTLD_NOW | RTLD_NOLOAD);
    printf("nothing loaded: %d, NOLOAD %s\n", loaded(), one ? "found" : "null");
    one = dlopen("./no_such_object.so", RTLD_NOW);
    printf("missing object: %s,", one ? "opened" : "null");
    printf(" error %s\n", dlerror() ? "set" : "none");
    printf("error read once: %s\n", dlerror() ? "set" : "none");

    one = dlopen(DL_ONE, RTLD_NOW | RTLD_LOCAL);
    printf("one: %s events %d loaded %d\n", one ? "ok" : "null", events, loaded());
    f = (int (*)(void))dlsym(one, "one_value");
    state = (int *)dlsym(one, "one_state");
    printf("one_value %d state %d\n", f ? f() : -1, state ? *state : -1);
    *state = 55;
    printf("local: RTLD_DEFAULT %s\n", dlsym(RTLD_DEFAULT, "one_value") ? "sees it" : "does not see it");
    printf("missing symbol: %s,", dlsym(one, "no_such_symbol") ? "found" : "null");
    printf(" error %s\n", dlerror() ? "set" : "none");
    printf("hidden symbol: %s\n", dlsym(one, "one_hidden") ? "found" : "null");
    printf("calls back into the program: %d\n", ((int (*)(void))dlsym(one, "one_calls_main"))());
    printf("program's symbols: %d %s\n", ((int (*)(void))dlsym(RTLD_DEFAULT, "main_fn"))(), dlsym(RTLD_DEFAULT, "printf") ? "printf" : "no printf");
    self = dlopen(0, RTLD_NOW);
    printf("handle of the program: %d\n", self && dlsym(self, "main_fn") == (void *)main_fn);

    one2 = dlopen(DL_ONE, RTLD_NOW);
    printf("again: same handle %d events %d state %d\n", one == one2, events, *state);
    dlclose(one2);
    printf("after one dlclose: loaded %d events %d state %d\n", loaded(), events, *state);

    two = dlopen(DL_TWO, RTLD_NOW);
    printf("two: %s events %d loaded %d\n", two ? "ok" : "null", events, loaded());
    printf("two_value %d (through one: state %d)\n", ((int (*)(void))dlsym(two, "two_value"))(), *state);
    printf("one's symbol through two's handle: %s\n", dlsym(two, "one_value") ? "found" : "null");
    printf("shadowed: program %d, object's own call %d\n", shadowed(), ((int (*)(void))dlsym(two, "two_shadowed"))());
    printf("RTLD_NEXT from the object: %d\n", ((int (*)(void))dlsym(two, "two_next"))());
    if (dladdr(dlsym(two, "two_value"), &info))
        printf("dladdr: %s in %s\n", info.dli_sname ? info.dli_sname : "?", strstr(info.dli_fname, "dl_two") ? "dl_two" : "?");
    dlclose(one);
    printf("one closed, two still needs it: loaded %d events %d two_value %d\n", loaded(), events, ((int (*)(void))dlsym(two, "two_value"))());
    dlclose(two);
    printf("both closed: loaded %d events %d\n", loaded(), events);

    one = dlopen(DL_ONE, RTLD_NOW | RTLD_GLOBAL);
    state = (int *)dlsym(one, "one_state");
    printf("loaded afresh: events %d state %d\n", events, state ? *state : -1);
    printf("global: RTLD_DEFAULT %s\n", dlsym(RTLD_DEFAULT, "one_value") ? "sees it" : "does not see it");
    one2 = dlopen(DL_TWO, RTLD_NOW | RTLD_NODELETE);
    dlclose(one2);
    printf("NODELETE: loaded %d events %d\n", loaded(), events);
    return 0;
}
