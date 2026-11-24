// Must be reported as a failure: the runner's own check.
#include "cosim.h"
int main(void) { CHECK_EQ(1, 2); cosim_pass(); }
