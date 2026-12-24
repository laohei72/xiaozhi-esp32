#include "build_metadata.h"
#include "xiaozhi_build_info.h"

extern "C" {
const XiaozhiBuildMetadata xiaozhiBuildMetadata __attribute__((used)) = {
    {'X', 'Z', 'B', 'L', 'D', '0', '0', '1'},
    1,
    XIAOZHI_BUILD_VERSION,
    XIAOZHI_BUILD_DATETIME,
    XIAOZHI_GIT_COMMIT
};
}
