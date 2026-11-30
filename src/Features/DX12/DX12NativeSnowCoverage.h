#pragma once

#include "DX12Resources.h"
#include <array>
#include <memory>
#include <unordered_map>
#include <vector>
#include <xxhash.h>

namespace DX12Native
{
	// Stable placed-shape identity plus original geometry/attribute content.
	// Engine pointers, TLAS ordinals, transforms and frame stamps are not keys:
	// the baked field follows the geometry in its local triangle domain.
	using SnowGeometrySignature = std::array<uint64_t, 6>;
	inline SnowGeometrySignature SnowSignature(const DX12::Shape& shape)
	{
		const auto p=XXH3_128bits(shape.positions.data(),shape.positions.size()*sizeof(float3));
		const auto i=XXH3_128bits(shape.indices.data(),shape.indices.size()*sizeof(uint32_t));
		const auto a=shape.material ? XXH3_128bits(shape.material->vertexBytes.data(),shape.material->vertexBytes.size()) : XXH128_hash_t{};
		return {p.low64,p.high64,i.low64,i.high64,a.low64,a.high64};
	}
	struct BakedSnowCoverage
	{
		uint64_t identity=0;
		SnowGeometrySignature signature{};
		// Header: status, primitive count, then {byte offset, subdivision count}
		// per primitive. A zero subdivision count encodes uniform UNORM8
		// coverage directly in the offset word; otherwise samples are packed
		// four per uint in triangular barycentric order.
		std::vector<uint32_t> words;
	};
	using SnowCoverageCatalog=std::unordered_multimap<uint64_t,std::shared_ptr<const BakedSnowCoverage>>;
	inline std::shared_ptr<const BakedSnowCoverage> FindBakedSnow(const SnowCoverageCatalog& catalog,const DX12::Shape& shape)
	{
		const auto [first,rangeEnd]=catalog.equal_range(shape.identity);
		if(first==rangeEnd) return {};
		const auto signature=SnowSignature(shape);
		for(auto it=first;it!=rangeEnd;++it)
			if(it->second->signature==signature) return it->second;
		return {};
	}
	// Render-thread writes; the acceleration worker receives immutable snapshots.
	// Scope transitions release GPU scene buffers, not the authoritative CPU bake.
	class SnowCoverageStore
	{
	public:
		uint64_t Revision() const { return revision; }
		std::shared_ptr<const BakedSnowCoverage> Find(uint32_t scope,const DX12::Shape& shape) const
		{
			const auto it=scopes.find(scope);
			return it==scopes.end()?nullptr:FindBakedSnow(it->second,shape);
		}
		std::shared_ptr<const SnowCoverageCatalog> Snapshot(uint32_t scope) const
		{
			const auto it=scopes.find(scope);
			return it==scopes.end()?nullptr:std::make_shared<const SnowCoverageCatalog>(it->second);
		}
		void Publish(uint32_t scope,std::shared_ptr<const BakedSnowCoverage> value)
		{
			if(!scope || !value || !value->identity || value->words.size()<2u || value->words[0]!=0u) return;
			auto& catalog=scopes[scope];
			const auto [first,rangeEnd]=catalog.equal_range(value->identity);
			for(auto it=first;it!=rangeEnd;++it) if(it->second->signature==value->signature) return;
			catalog.emplace(value->identity,std::move(value));
			++revision;
		}
	private:
		std::unordered_map<uint32_t,SnowCoverageCatalog> scopes;
		uint64_t revision=0;
	};

	// A measured acquisition layout, not a resident coverage representation.
	struct SnowBakePlan
	{
		uint64_t identity=0, bytes=0;
		uint32_t scope=0;
		SnowGeometrySignature signature{};
		std::vector<uint32_t> header, packed, partial;
		uint32_t nextWord=0, nextPrimitive=0;
	};
}
