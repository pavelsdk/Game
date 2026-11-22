#include "../Kernel/Kernel.h"

#include <stdio.h>

int main()
{
	printf("kernel version is %s\n", Kernel_GetVersion());
	return 0;
}