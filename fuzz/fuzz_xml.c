/* SPDX-License-Identifier: MIT */
/* Feeds random input to the DAV XML reader. From the project root:
 *   clang -g -O1 -fsanitize=fuzzer,address,undefined -I. fuzz/fuzz_xml.c dav/dav_xml.c -o fuzz_xml
 *   ./fuzz_xml -max_total_time=60 */
#include <stddef.h>
#include <stdint.h>
#include "dav/dav_xml.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	char err[128];
	dav_xml_free(dav_xml_parse((const char *)data, size, err, sizeof(err)));
	return 0;
}
