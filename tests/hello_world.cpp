#include <string>
#include <iiLocalLLM.h>

#include <iostream>

static_assert(__cplusplus >= 202302L, "C++23 is required");

int main()
{
    const std::string message = iiLocalLLM::helloWorld();
    std::cout << message << '\n';
    return message == std::string("Hello world!") ? 0 : 1;
}
