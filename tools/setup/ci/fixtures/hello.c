#include <stdio.h>

int main(void)
{
    unsigned long sum = 0;
    for (unsigned long i = 1; i <= 1000000; i++)
        sum += i % 7;
    printf("hello from C, sum %lu\n", sum);
    return 0;
}
