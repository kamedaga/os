#include <stdint.h>

/* ELFヘッダーを直接読める境界に置く。文字列リテラルの終端はELFに含めない。 */
_Alignas(8) const unsigned char service_image[] =
#include "service.inc"
;
const uint64_t service_size = sizeof service_image - 1;
