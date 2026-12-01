__has_c_attribute(nodiscard) __has_c_attribute(__fallthrough__) __has_c_attribute(gnu::unused) __has_c_attribute(__gnu__::__packed__) __has_c_attribute(gnu::nosuch) __has_c_attribute(clang::unused) __has_c_attribute(nosuch) __has_attribute(unused) __has_attribute(nosuch)
#if __has_c_attribute(maybe_unused) >= 202106L && !__has_c_attribute(clang::foo) && __has_c_attribute(deprecated) && __has_c_attribute(noreturn)
yes
#endif
