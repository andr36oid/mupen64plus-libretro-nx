#pragma once

// Included only by opengl_Wrapper.cpp. Follow the producer's logical GL calls,
// before priority scheduling, texture-name prefetch or GL-thread execution.
// All writes and the VI checkpoints run on the emulation thread.
#ifdef N64A35_BENCH
#include <cstring>
#include <type_traits>
#include "../opengl_Attributes.h"
#define XXH_INLINE_ALL
#include "xxHash/xxhash.h"

namespace opengl {
namespace bench {
	static uint64_t hash;
	static uint64_t calls;

	constexpr uint64_t id(const char *s, uint64_t h = 14695981039346656037ull)
	{
		return *s ? id(s + 1, (h ^ *s) * 1099511628211ull) : h;
	}

	// One word per scalar, including the exact float bits. No addresses,
	// struct padding or implementation-defined std::hash values in the stream.
	template<class T> static void add(T v)
	{
		static_assert(!std::is_pointer<T>::value && sizeof(T) <= 8, "encode GL pointer inputs explicitly");
		uint64_t word = 0;
		std::memcpy(&word, &v, sizeof(v));
		hash = (hash ^ word) * 0x9e3779b185ebca87ull;
		hash = (hash << 27) | (hash >> 37);
	}

	template<class... Args> static void call(uint64_t tag, Args... args)
	{
		++calls;
		add(tag);
		int ordered[] = {0, (add(args), 0)...};
		(void)ordered;
	}

	static void bytes(const void *p, size_t n)
	{
		add(p ? n : SIZE_MAX);
		if (p && n)
			hash = XXH3_64bits_withSeed(p, n, hash);
	}

	static void upload(const PoolBufferPointer &data)
	{
		bytes(OpenGlCommand::m_ringBufferPool.getBufferFromPool(data), data.getSize());
	}

	static void string(const char *s)
	{
		bytes(s, s ? std::strlen(s) : 0);
	}

	static void strings(GLsizei count, const GLchar *const *names)
	{
		for (GLsizei i = 0; i < count; ++i)
			string(names[i]);
	}

	static void sources(const std::vector<std::string> &src)
	{
		for (const auto &s : src)
			bytes(s.data(), s.size());
	}

	// Priority creates can overtake queued deletes. The driver may reuse
	// an old name or issue a fresh one for the very same logical object.
	// Keep one allocation sequence per object kind. Leave GL_NONE / zero
	// and names supplied outside the wrapper distinct from generated IDs.
	struct ObjectNames {
		std::unordered_map<GLuint, GLuint> live;
		GLuint next = 0;

		void generated(GLsizei n, const GLuint *names)
		{
			for (GLsizei i = 0; i < n; ++i) {
				if (names[i])
					live[names[i]] = ++next;
			}
		}

		uint64_t operator()(GLuint name) const
		{
			auto it = live.find(name);
			return it == live.end() ? (uint64_t(1) << 32) | name : it->second;
		}

		void deleted(GLsizei n, const GLuint *names)
		{
			for (GLsizei i = 0; i < n; ++i) {
				add((*this)(names[i]));
				live.erase(names[i]);
			}
		}
	};

	static ObjectNames texture, framebufferName, renderbufferName, bufferName, vertexArrayName;
	// Shaders/programs marked for deletion can remain attached/current.
	// Their logical name remains valid until a create reuses the GL name.
	static ObjectNames programName, shaderName;

	static std::unordered_map<const void *, unsigned> handles;
	static unsigned nextHandle;
	static unsigned handle(const void *p)
	{
		if (!p)
			return 0;
		unsigned &v = handles[p];
		if (!v)
			v = ++nextHandle;
		return v;
	}

	// Client arrays in UnbufferedDrawer are interleaved floats and bytes.
	// The wrapper copies a whole span (even an extra vertex for DrawArrays).
	// Hash only the attributes and indices actually referenced, in GL order.
	static void vertices(const PoolBufferPointer &buffer, GLsizei count, GLint first,
		const void *indices = nullptr, int indexSize = 0)
	{
		const char *base = OpenGlCommand::m_ringBufferPool.getBufferFromPool(buffer);
		const auto &attrs = GlVertexAttribPointerManager::benchAttributes();
		for (int i = 0; i < MaxAttribIndex; ++i) {
			auto it = attrs.find(i);
			if (it == attrs.end() || !it->second.m_enabled)
				continue;
			const auto &a = it->second;
			const size_t offset = uintptr_t(a.m_pointer) - uintptr_t(GlVertexAttribPointerManager::getSmallestPtr());
			const size_t size = a.m_size * (a.m_type == GL_FLOAT ? sizeof(GLfloat) : 1);
			add(i);
			add(offset);
			for (GLsizei j = 0; j < count; ++j) {
				GLuint index = first + j;
				if (indices) {
					index = 0;
					std::memcpy(&index, static_cast<const char *>(indices) + j * indexSize, indexSize);
				}
				const size_t pos = offset + size_t(index) * a.m_stride;
				bytes(pos <= buffer.getSize() && size <= buffer.getSize() - pos ? base + pos : nullptr, size);
			}
		}
	}

	// Coherent persistent VBO/EBO writes bypass the wrapper entirely.
	void mappedWrite(GLuint name, GLintptr offset, const void *data, size_t size)
	{
		call(id("mappedWrite"), bufferName(name), offset);
		bytes(data, size);
	}

	extern "C" void n64a35_gl_reset()
	{
		// Names allocated before the state was loaded remain live.
		hash = id("GLideN64");
		calls = 0;
	}

	extern "C" uint64_t n64a35_gl_hash(uint64_t *count)
	{
		*count = calls;
		return hash;
	}
}
}
#define BENCH_GL(...) bench::call(bench::id(__func__), ##__VA_ARGS__)
#define BENCH_DATA(...) bench::__VA_ARGS__
#else
#define BENCH_GL(...) ((void)0)
#define BENCH_DATA(...) ((void)0)
#endif
