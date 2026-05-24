#ifndef KICKALLOC_CONTAINERS_H
#define KICKALLOC_CONTAINERS_H

#include <string>
#include <vector>

#include "kickalloc/pool_allocator.h"

// Convenience aliases for hosted builds. Kept out of pool_allocator.h so a
// freestanding consumer can use the allocator without <string>/<vector>.
namespace kickalloc
{
    template<typename T>
    using vector = std::vector<T, PoolAllocator<T>>;

    using string = std::basic_string<char, std::char_traits<char>, PoolAllocator<char>>;
}

#endif
