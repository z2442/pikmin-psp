#pragma once
#include "Dolphin/gx.h"

namespace PikminPsp {

// Identifies the model whose display lists are being drawn. Lists drawn
// outside a scope, or before a revision is bound, are never cached.
struct MeshValidationScope {
	MeshValidationScope();
	~MeshValidationScope();
	MeshValidationScope(const MeshValidationScope&) = delete;
	MeshValidationScope& operator=(const MeshValidationScope&) = delete;
	MeshValidationScope* previous;
	u64 modelRevision;
};
// A revision is unique across model lifetimes. Callers must replace it after
// editing source arrays or display-list bytes; matrix/material changes stay live.
u64 nextMeshRevision();
void bindMeshRevision(u64 revision);

} // namespace PikminPsp
