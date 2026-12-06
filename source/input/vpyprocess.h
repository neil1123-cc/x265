#ifndef X265_VPYPROCESS_H
#define X265_VPYPROCESS_H

#include "input.h"

namespace X265_NS {

InputFile* openVPYInput(InputFileInfo& info);
int runVPYWorker(int argc, char** argv);

}
#endif
