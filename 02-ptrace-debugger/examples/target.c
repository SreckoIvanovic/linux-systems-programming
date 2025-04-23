#include <stdio.h>

static int multiply(int left, int right)
{
	return left * right;
}

int main(void)
{
	int value = multiply(6, 7);
	printf("result=%d\n", value);
	return 0;
}
