/* Dinit entry point - C23 conversion.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>

int dinit_main(int argc, char **argv);

int main(int argc, char **argv)
{
    int r = dinit_main(argc, argv);
    return r;
}
