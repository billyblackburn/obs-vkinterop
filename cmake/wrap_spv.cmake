file(READ "${INPUT}" SPV_WORDS)
file(WRITE "${OUTPUT}" "#ifndef DEMO_COMP_SPV_H\n#define DEMO_COMP_SPV_H\n#include <stdint.h>\nstatic const uint32_t demo_comp_spv[] = ${SPV_WORDS};\n#endif\n")
