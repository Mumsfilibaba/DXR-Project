#pragma once
#include "Core/Stats/Stats.h"

// -------------------------------------------------------------------------------------------
// Scene Stats
// -------------------------------------------------------------------------------------------

STAT_DECLARE_EXTERN(RENDERER_API, STAT_Scene_StaticMeshCount);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_Scene_PointLightCount);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_Scene_MaterialCount);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_Scene_LightProbeCount);

// -------------------------------------------------------------------------------------------
// Rendering Stats (per-frame, reset each frame)
// -------------------------------------------------------------------------------------------

STAT_DECLARE_EXTERN(RENDERER_API, STAT_Render_ObjectsTested);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_Render_ObjectsVisible);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_Render_ObjectsCulled);

STAT_DECLARE_EXTERN(RENDERER_API, STAT_Render_MeshBatchCount);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_Render_MeshReferenceCount);

// -------------------------------------------------------------------------------------------
// Ray Tracing Stats (per-frame, set in FRayTracingSceneBuilder::BuildSceneAccelerationData; zeroed when RT is inactive)
// -------------------------------------------------------------------------------------------

STAT_DECLARE_EXTERN(RENDERER_API, STAT_RT_Active);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_RT_InstanceCount);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_RT_HitGroupCount);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_RT_GeometryTableRows);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_RT_LazyBLASBuildsThisFrame);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_RT_BLASCacheLoadsThisFrame);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_RT_AlphaTests);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_RT_OpacityMicromapInstances);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_RT_OpacityMicromapEntries);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_RT_OpacityMicromapData);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_RT_OpacityMicroTriangles);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_RT_UnknownMicroTriangles);
STAT_DECLARE_EXTERN(RENDERER_API, STAT_RT_SkippedNullGeometry);
