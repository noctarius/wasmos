/* libdlc.wlp - a library dlopen must refuse: it imports a function no module
 * of the link set defines and no host call provides (doc 41, "Symbol
 * Resolution"). Its counter makes it import the link set's memory, as the
 * link-set profile requires of a library. */

extern int dlc_defined_nowhere(int x);

int dlc_calls;

int dlc_call(int x) {
    dlc_calls++;
    return dlc_defined_nowhere(x);
}
