/* Dinit entry point.
 *
 * SPDX-License-Identifier: 0BSD
 */

#include <stdio.h>

int dc23_dinit_main(int argc, char **argv);

int main(int argc, char **argv)
{
    int r = dc23_dinit_main(argc, argv);
    return r;
}
