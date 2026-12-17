#pragma once

#include <memory>
#include <vector>
#include <atomic>

namespace opengl {

	class PoolObject {
	public:
		virtual ~PoolObject() = default;

		bool isInUse() const { return m_inUse.load(std::memory_order_acquire); }
		void setInUse(bool inUse) { m_inUse.store(inUse, std::memory_order_release); }

	private:
		friend class OpenGlCommandPool;
		std::atomic<bool> m_inUse{false};
		PoolObject *m_next = nullptr; // producer only
	};

	class OpenGlCommandPool
	{
	public:
		static OpenGlCommandPool& get() { return s_pool; }

		int getNextAvailablePool();

		template<class Command>
		Command *acquire(int poolId)
		{
			// One ring per command type. Only the producer moves the cursor or
			// inserts nodes. The consumer publishes completion via setInUse(false).
			Ring &ring = m_rings[poolId];
			PoolObject *object = ring.first;
			if (object && !object->isInUse()) {
				ring.first = object->m_next;
				ring.last = object;
			} else {
				// Oldest still busy: grow instead of scanning or blocking.
				object = addObject(ring, std::unique_ptr<PoolObject>(new Command));
			}
			object->setInUse(true);
			return static_cast<Command *>(object);
		}

	private:
		struct Ring {
			PoolObject *first = nullptr;
			PoolObject *last = nullptr;
		};

		PoolObject *addObject(Ring &ring, std::unique_ptr<PoolObject> object);

		static OpenGlCommandPool s_pool;
		std::vector<Ring> m_rings;
		std::vector<std::unique_ptr<PoolObject>> m_objects;
	};
}
