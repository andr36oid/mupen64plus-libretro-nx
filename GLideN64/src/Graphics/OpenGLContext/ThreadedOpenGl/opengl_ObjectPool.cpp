#include "opengl_ObjectPool.h"

namespace opengl {

	int OpenGlCommandPool::getNextAvailablePool()
	{
		m_rings.emplace_back();
		return static_cast<int>(m_rings.size() - 1);
	}

	PoolObject *OpenGlCommandPool::addObject(Ring &ring, std::unique_ptr<PoolObject> object)
	{
		PoolObject *node = object.get();
		m_objects.push_back(std::move(object));
		if (ring.last)
			ring.last->m_next = node;
		else
			ring.first = node;
		node->m_next = ring.first;
		ring.last = node;
		return node;
	}
}
