// Drop-in tbbmalloc.dll for HatinTimeGame.exe: TBB 3.0's C allocation interface, served
// by mimalloc. The game imports scalable_malloc, scalable_free, scalable_realloc and
// scalable_msize; the rest of the original export table is provided so nothing that
// expects the full library fails to bind. Semantics follow TBB's, not mimalloc's, where
// the two differ (zero-size realloc, null msize, invalid alignment).

#include <mimalloc.h>

#include <errno.h>
#include <stddef.h>
#include <string.h>

typedef void (*free_fn)(void*);
typedef void* (*realloc_fn)(void*, size_t);
typedef size_t (*msize_fn)(void*);

static int is_power_of_two(size_t x)
{
	return x != 0 && (x & (x - 1)) == 0;
}

void* scalable_malloc(size_t size)
{
	return mi_malloc(size);
}

void scalable_free(void* ptr)
{
	mi_free(ptr);
}

void* scalable_realloc(void* ptr, size_t size)
{
	if (ptr != NULL && size == 0)
	{
		mi_free(ptr);
		return NULL;
	}
	return mi_realloc(ptr, size);
}

void* scalable_calloc(size_t count, size_t size)
{
	return mi_calloc(count, size);
}

size_t scalable_msize(void* ptr)
{
	if (ptr == NULL)
	{
		errno = EINVAL;
		return 0;
	}
	return mi_usable_size(ptr);
}

int scalable_posix_memalign(void** memptr, size_t alignment, size_t size)
{
	return mi_posix_memalign(memptr, alignment, size);
}

void* scalable_aligned_malloc(size_t size, size_t alignment)
{
	if (!is_power_of_two(alignment) || size == 0)
	{
		errno = EINVAL;
		return NULL;
	}
	return mi_malloc_aligned(size, alignment);
}

void* scalable_aligned_realloc(void* ptr, size_t size, size_t alignment)
{
	if (!is_power_of_two(alignment))
	{
		errno = EINVAL;
		return NULL;
	}
	if (ptr == NULL)
	{
		return size != 0 ? mi_malloc_aligned(size, alignment) : NULL;
	}
	if (size == 0)
	{
		mi_free(ptr);
		return NULL;
	}
	return mi_realloc_aligned(ptr, size, alignment);
}

void scalable_aligned_free(void* ptr)
{
	mi_free(ptr);
}

// The safer_* variants exist for TBB's malloc-replacement proxy, which may be handed
// blocks from the CRT heap; those go back to the caller-supplied original functions.

void safer_scalable_free(void* ptr, free_fn original_free)
{
	if (ptr == NULL)
	{
		return;
	}
	if (mi_any_heap_contains(ptr))
	{
		mi_free(ptr);
	}
	else if (original_free != NULL)
	{
		original_free(ptr);
	}
}

size_t safer_scalable_msize(void* ptr, msize_fn original_msize)
{
	if (ptr == NULL)
	{
		errno = EINVAL;
		return 0;
	}
	if (mi_any_heap_contains(ptr))
	{
		return mi_usable_size(ptr);
	}
	return original_msize != NULL ? original_msize(ptr) : 0;
}

void* safer_scalable_realloc(void* ptr, size_t size, void* original_realloc)
{
	if (ptr == NULL || mi_any_heap_contains(ptr))
	{
		return scalable_realloc(ptr, size);
	}
	if (original_realloc != NULL)
	{
		return ((realloc_fn)original_realloc)(ptr, size);
	}
	errno = EINVAL;
	return NULL;
}

void* safer_scalable_aligned_realloc(void* ptr, size_t size, size_t alignment, void* original_msize)
{
	if (ptr == NULL || mi_any_heap_contains(ptr))
	{
		return scalable_aligned_realloc(ptr, size, alignment);
	}
	if (!is_power_of_two(alignment) || original_msize == NULL)
	{
		errno = EINVAL;
		return NULL;
	}
	// A foreign block cannot be freed here; like TBB, copy it into a new block and leave
	// the original to its owner.
	void* result = size != 0 ? mi_malloc_aligned(size, alignment) : NULL;
	if (result != NULL)
	{
		const size_t old_size = ((msize_fn)original_msize)(ptr);
		memcpy(result, ptr, old_size < size ? old_size : size);
	}
	return result;
}
