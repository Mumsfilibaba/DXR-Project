## Physics Engine Design and Integration Plan

This is the planning half of the physics work. It describes the custom physics library we will build, how it plugs into the engine, and the order we build it in. It assumes you have read [01-PhysicsPrimer.md](01-PhysicsPrimer.md), or at least know what a broad phase, a contact manifold and a solver are.

**Status:** proposal, open for review. Nothing here is implemented yet. Section [12. Decisions and Open Questions](#12-decisions-and-open-questions) lists what has been decided so far and what still needs your input.

### Contents
- [1. Summary](#1-summary)
- [2. Goals and Non-Goals](#2-goals-and-non-goals)
- [3. What the Engine Looks Like Today](#3-what-the-engine-looks-like-today)
- [4. Architecture Overview](#4-architecture-overview)
- [5. Key Design Decisions](#5-key-design-decisions)
- [6. The Physics Module](#6-the-physics-module)
- [7. Engine Integration](#7-engine-integration)
- [8. Later: Work Outside This Plan](#8-later-work-outside-this-plan)
- [9. Testing and Benchmarks](#9-testing-and-benchmarks)
- [10. Milestones](#10-milestones)
- [11. Risks](#11-risks)
- [12. Decisions and Open Questions](#12-decisions-and-open-questions)

---

### 1. Summary

We will add a new runtime module, **`Runtime/Physics`**, that depends only on `Core`. It contains a 3D rigid-body physics engine, modeled on the best modern designs (Box2D v3's solver, Jolt's 3D architecture). The `Engine` module gains collider and rigid-body components, plus a small manager that keeps actors and physics bodies in sync. The renderer needs no changes to show simulated objects, because it already reads every static mesh's world transform each frame.

**Scope:** rigid bodies and joints, in milestones M0 to M6. The plan sticks to work that needs as little as possible from the rest of the engine. Every change outside `Runtime/Physics` is listed at the start of [section 7](#7-engine-integration). Features that need another engine system first, such as ragdolls (animation) or GPU hair and fluids, are not planned now; they are collected in [section 8](#8-later-work-outside-this-plan).

The headline choices:

| Area | Choice |
| --- | --- |
| Module | `Runtime/Physics`, depends on `Core` only, exports `PHYSICS_API` |
| Time | Fixed 60 Hz step with an accumulator and render interpolation |
| Solver | Impulse-based **soft-step** solver: substeps, soft contacts, warm starting, relax pass, restitution pass |
| Broad phase | Two **dynamic AABB trees** (static and moving), fat AABBs, query only what moved |
| Narrow phase | Dispatch table by shape pair: analytic for primitives, **SAT** for boxes and hulls, **GJK/EPA** fallback |
| Shapes | Sphere, capsule, box, convex hull, compound, **triangle mesh** (static and kinematic, exact triangles), height field later |
| Dynamic concave meshes | **Our own convex decomposition** (voxel-guided splitting, mesh-accurate hulls) into a compound of hulls, cooked once per `FMesh` and shared |
| Scale | Sleeping with islands, SoA body storage, a per-step stack allocator, then parallel narrow phase, graph-colored parallel solver and SIMD |
| Fast objects | Speculative contacts by default, TOI sweeps for bodies flagged as bullets |
| Determinism | **Bit-identical results across Windows and macOS** (x64 and Apple silicon), any thread count and any SIMD backend, from M0. That takes precise floating point in the build settings and the physics module's own exact math. Core's code stays unchanged |
| Engine API | Unity-style components: `F*ColliderComponent` plus an optional `FRigidBodyComponent`. Colliders without a rigid body are static |
| Later | Ragdolls, cloth, water, fluids and hair are **not planned now**, because each waits on another engine system (section 8). v1 keeps the door open with a solver-independent collision layer and a step built as a pipeline of systems |

---

### 2. Goals and Non-Goals

#### Goals for the first version (v1)

1. **Rigid bodies for the content the engine has today**: static meshes, the `MeshFactory` primitives, and imported OBJ and FBX models.
2. **Colliders**: sphere, box, capsule, convex hull, compound, and triangle mesh.
3. **Accurate triangle meshes**: exact triangle collision for static and kinematic meshes, and convex decomposition for dynamic ones.
4. **Many objects**: stable piles and stacks with thousands of bodies. Targets are in [Milestones](#10-milestones).
5. **Velocity and forces**: set velocities, apply forces, impulses and torques, gravity, damping, mass from density.
6. **Gameplay basics**: raycasts, shape casts, overlaps, triggers, contact events, collision filtering.
7. **Tooling**: debug visualization, profiler scopes, console variables, and editor Play/Pause/Stop that behaves correctly.
8. **Testability**: the physics module builds and runs headless in its own test target.
9. **Cross-platform determinism**: the same starting state and inputs give bit-identical results on every supported platform, so lockstep networking, rollback, input replays and reproducible bug reports are possible ([6.12](#612-cross-platform-determinism)).

#### Non-goals for v1

- Joints. They come right after v1, in milestone M6.
- Everything in [section 8](#8-later-work-outside-this-plan): ragdolls, cloth, ropes, soft bodies, buoyancy and water, particle fluids, hair, and height-field terrain. Each needs another engine system first, so none of them is planned now.
- GPU simulation. Shader compilers in GPU drivers optimize floating point freely, so GPU results generally can't be made bit-identical across vendors and drivers. If GPU systems come later, they will be visual-only effects that never feed back into gameplay.
- The networking code itself (lockstep, rollback). The physics library provides what it needs: determinism, step numbers, state snapshots and state hashes.
- Double precision or huge worlds (origin rebasing).

---

### 3. What the Engine Looks Like Today

These are the findings from reading the code that shape the design.

**Game loop and world.** `FEngineLoop::Tick` calls `FEngine::Tick` (`Runtime/Engine/Engine.cpp`), which ticks the game module only while playing and then calls `FWorld::Tick`. `FWorld::Tick` (`Runtime/Engine/World/World.cpp`) is a single pass: tick every tickable actor (game code only runs while playing), destroy pending actors, update the active camera. There is no fixed-step or post-physics phase yet.

**Actors and transforms.** `FActorTransform` (`Runtime/Engine/World/Actors/Actor.h`) stores translation, **Euler rotation**, scale, a composed matrix, and a **`Version` counter that increments on every change**. Matrices are row-vector style (`Scale * Rotation * Translation`). Actors can be attached to parents, and `SetWorldTransformMatrix` handles the conversion to relative space. The world axes come from `Core/Math/Vector3.cpp`: **+Y up, +Z forward, +X right** (left-handed).

**Components.** `FActorComponent` has `Start`, `EndPlay` and `Tick`. Registration with the world is done with explicit casts: `FWorld::AddActor`, `FWorld::RemoveActor` and `FActor::AddComponent` each look for `FSceneComponent` and forward it to the renderer's `IScene`. There is no generic "component registered" hook.

**Rendering picks up transforms automatically.** `FScene::CollectRenderUpdates` (`Runtime/Renderer/Scene/Scene.cpp`) reads `GetActorOwner()->GetWorldTransform()` for every `FStaticMeshComponent`, every frame. **If physics writes actor transforms, rendering just works.**

**Meshes keep no CPU geometry.** `FMesh` (`Runtime/Engine/Resources/Model.h`) uploads vertex and index buffers to the GPU and keeps only the RHI buffers, the AABB and the submesh table. CPU positions exist only in `FMeshData` during creation, and in one of two places:
- `FMeshData::Vertices[i].Position`, for fresh imports and for `MeshFactory`.
- `FMeshData::PackedStreams[EVertexStreamIndex::Position]`, for meshes loaded from the `.dxrmesh` cache (`PackedVertexCount > 0`). The format is `R32G32B32_Float`, so it can be read directly as an array of `Vector3`.

Physics needs a CPU copy, so this is a required engine change (see [7.7](#77-mesh-collision-data)).

**Existing "physics".** `FKinematicMovementComponent` integrates gravity and despawns below a Y threshold. The Sandbox uses it for projectile spheres (`Sandbox/SandboxProjectile.cpp`, with gravity −20). This is the first thing a real rigid body replaces.

**Play and Stop.** `FEditorEngine::StartPlay` captures an `FWorldSnapshot` of every actor transform. `StopPlay` calls `World->EndPlay()` and then restores the snapshot. Physics state (velocities, sleep, contacts) must reset on Stop too, and must pick up the restored transforms.

**Building blocks already in Core:**
- `Vector3`, `Quaternion` (including `FromEuler`, `ToEuler`, `ToMatrix4`), `Matrix3`, `Matrix4`, `FAABB`, and the SSE/NEON `VectorMath` layer.
- `Tasks::Launch` (with prerequisites), `Tasks::ParallelFor` and `Tasks::ParallelForRange` on the task graph.
- `FMemoryStack` for per-step scratch memory.
- Containers: `TArray`, `TMap`, `TSet`, `TBitArray`, `TOptional`. Intrusive ref counting with `FRefCounted` and `TSharedRef`.
- `TAutoConsoleVariable` for settings, and `TRACE_SCOPE` for the frame profiler.
- The build system generates a `<MODULE>_API` export macro for each module, so a `Physics` module gets `PHYSICS_API` for free.

**Things that break cross-platform determinism today.** Physics works around all of them without changing Core's code (see [6.12](#612-cross-platform-determinism)):
- **Every module builds with fast floating point.** `BuildTool_Rule.lua` sets `FloatingPoint = "Fast"` as the default (`/fp:fast` on MSVC, `-ffast-math` on Clang, with `-fno-finite-math-only` added on macOS). That lets each compiler reorder and approximate math differently. A module can override it, but none does. The build also has a `--monolithic` option that links every module statically into one executable.
- **Clang fuses multiply-adds by default.** Without `-ffp-contract=off`, Clang turns `a * b + c` into a single FMA instruction on Apple silicon, while MSVC on x64 does not, so the same source rounds differently.
- **Approximate reciprocal square root in normalization.** The SIMD paths of `Quaternion::Normalize` and `Vector4`'s normalize use `VectorRecipSqrt`: `_mm_rsqrt_ps` on x86 and `vrsqrteq_f32` on ARM. These are hardware *estimates* that differ between Intel, AMD and Apple chips, and they are low precision.
- **Different summation orders between backends.** The SSE4.1 backend's dot product uses `_mm_dp_ps`, which adds a 4-wide product as `(x + y) + (z + w)`, while the scalar order is `((x + y) + z) + w`.
- **Trigonometry comes from the C runtime.** `Math::Sin`, `Cos`, `Atan2`, `Acos` and the others call `::sinf` and friends through `IPlatformMath`, and those differ between Microsoft's and Apple's runtimes. They are used by `Quaternion::FromEuler`, `ToEuler` and the `Matrix4` rotation builders, which convert actor rotations. `Math::Sqrt` calls `::sqrtf`, which is exact on every platform and therefore fine.

**Gaps that physics needs filled elsewhere:**
- **There is no general debug line drawing.** `FDebugRenderer` (`Runtime/Renderer/DebugRendering.cpp`) has line-list pipelines but only draws object AABBs, lights and probes. Physics debug drawing needs a generic per-frame line list.

**Missing systems that block later work** ([section 8](#8-later-work-outside-this-plan)), not this plan:
- **There is no skeletal animation or skinned mesh.** Ragdolls, and cloth or hair on characters, depend on it.
- **There is no terrain**, so a height-field shape would have nothing to represent yet.

---

### 4. Architecture Overview

```mermaid
flowchart TB
    subgraph Game["Game code (Sandbox)"]
        G1[Spawns actors, adds collider and rigid body components,<br/>applies forces, reads contact events, raycasts]
    end

    subgraph Engine["Engine module"]
        C1["FSphere / FBox / FCapsule / FMesh ColliderComponent"]
        C2[FRigidBodyComponent]
        WP["FWorldPhysics<br/>(registration, transform sync,<br/>fixed-step accumulator, events)"]
        W[FWorld]
        W --> WP
        C1 --> WP
        C2 --> WP
    end

    subgraph Physics["Physics module (depends on Core only)"]
        PS[FPhysicsScene]
        BS[Body storage]
        SH["Shapes + cooking<br/>(hull builder, mesh BVH, decomposition)"]
        BP[Broad phase<br/>dynamic AABB trees]
        NP[Narrow phase<br/>dispatch table, manifolds]
        SV[Soft-step solver<br/>contacts, later joints]
        IS[Islands and sleeping]
        Q[Queries<br/>ray, shape cast, overlap]
        PS --> BS & BP & NP & SV & IS & Q
        NP --> SH
        Q --> BP & SH
    end

    subgraph Renderer["Renderer"]
        R1[FScene reads actor<br/>world transforms]
        R2[FDebugRenderer<br/>physics debug lines]
    end

    Game --> Engine
    WP --> PS
    W -. actor transforms .-> R1
    WP -. debug lines via FSceneRenderPacket .-> R2
    Physics --> Core[(Core)]
```

**Layering rules:**
- `Physics` knows nothing about actors, components, `FMesh` or the RHI. It sees transforms, shapes built from raw arrays, and IDs. That keeps it testable headless and reusable by tools.
- `Engine` owns the mapping between actors and bodies, and translates between `FActorTransform` and physics transforms.
- `Renderer` is unchanged for simulation. It only gains a generic debug-line input.

---

### 5. Key Design Decisions

Each decision lists the choice, the reason for it, and what we rejected.

**D1. A separate `Physics` module that depends only on `Core`.**
*Why:* it can be tested headless (no RHI, no window), it gives clean boundaries, it builds faster, and the editor and tools can use it. Jolt and Box2D are both structured this way.
*Rejected:* putting physics inside `Engine`. That would couple it to actors and the RHI and make unit testing painful.

**D2. Bodies are addressed by handle, not pointer.**
`FPhysicsBodyID` is a 32-bit index plus a 32-bit generation.
*Why:* body storage can be packed into SoA arrays and reused, and stale handles are detected instead of becoming dangling pointers. Jolt uses `BodyID` and Box2D v3 uses `b2BodyId` for the same reason.

**D3. Shapes are immutable, ref-counted and shared.**
Shapes derive from `FRefCounted` and are held with `TSharedRef`, matching the RHI resources. One cooked mesh shape serves every instance of that mesh.
*Why:* a thousand copies of the same rock cost one BVH, and immutability makes shapes safe to read from any thread.

**D4. Units and conventions.**
Meters, kilograms, seconds and radians. The physics frame is the engine frame (+Y up), with default gravity `(0, −9.81, 0)` (**decided**; a game such as the Sandbox can change the world gravity or use a per-body gravity scale). Rotations are quaternions inside physics; Euler angles only exist at the `FActorTransform` boundary. Physics bodies carry **no scale**: scale is baked into the shape when the body is created (see D9).

**D5. Fixed time step, 60 Hz by default, with interpolation.**
An accumulator runs at most `Physics.MaxStepsPerFrame` steps per frame. Render transforms are interpolated between the last two physics states.
*Why:* stability, determinism, and behavior that doesn't depend on the frame rate (primer section 3).

**D6. An impulse-based, substepped soft-step solver for rigid bodies.**
One collision pass per step, then N substeps (default 4), each doing: integrate velocities → warm start → solve with soft position correction → integrate positions → relax without position correction. After the substeps comes one restitution pass, then the impulses are stored for the next step's warm start.
*Why:* this is the most robust approach measured so far for rigid stacks and joints (Box2D v3's Soft Step, which came out of Catto's Solver2D comparison). Soft constraints remove Baumgarte tuning, and running collision detection only once per step keeps substeps cheap.
*Rejected:* plain PGS with Baumgarte (jittery, needs tuning). XPBD for rigid bodies (XPBD suits deformables, which are later work, see section 8). Exact LCP solvers (too slow).

**D7. Dynamic AABB tree broad phase, with separate static and moving trees.**
Fat AABBs (a fixed margin plus velocity prediction), a "moved" buffer, and pair discovery only for proxies that left their fat AABB. Static bodies are never paired with each other.
*Why:* handles mixed object sizes, doubles as the raycast and query structure, and costs almost nothing per frame for objects that barely move.
*Rejected for now:* sweep and prune (degrades with clustering, poor for queries) and a uniform grid (poor with mixed sizes). A grid or spatial hash will come back later for *particles* (fluids), where it is the right tool.

**D8. Narrow phase through a dispatch table indexed by shape-type pair.**
Specialized functions for the primitives, SAT plus clipping for box and hull pairs (Gregorius), and GJK/EPA with a convex radius as the general convex fallback. Triangle meshes go through a mid-phase BVH, run a convex-vs-triangle test per candidate triangle, and correct normals with active-edge information to avoid ghost collisions.
*Why:* this is fast, the dispatch is easy to extend, and every pair has a robust path.

**D9. Triangle meshes: exact when static, decomposed when dynamic.**
`ETriangleMeshUsage` per collider:
- `TriangleMesh`: exact triangles. Only allowed for static and kinematic bodies.
- `ConvexDecomposition` (the default for dynamic mesh colliders): a compound of convex hulls, cooked once per mesh by **our own decomposer** (**decided**: no third-party library, see [6.11](#611-custom-convex-decomposition)).
- `ConvexHull`: a single hull, the cheapest mesh option.
- `Auto`: chooses `TriangleMesh` when static, `ConvexDecomposition` when dynamic.

Mesh-vs-mesh collision (exact triangles on both sides) is not supported, which matches Jolt. An SDF path, as in PhysX 5, is a possible later extension.
*Why:* triangle surfaces have no volume, so dynamic triangle-vs-triangle collision is unstable and slow (primer section 6). Convex decomposition is the industry-standard answer and preserves concavity. Scale is baked into the cooked shapes. Non-uniform scale is supported for boxes, hulls and meshes (scale the vertices or extents), but spheres and capsules only take a uniform scale, using the largest axis with a warning.

**D10. Sleeping with persistent islands.**
Islands are built from the contact and joint graph and are used only for sleep and wake decisions, as in Box2D v3. The solver does not depend on islands for parallelism (see D11).

**D11. Threading that is single-threaded first, then parallel in stages, through the existing task graph.**
1. Make it correct on one thread.
2. Parallelize integration, the narrow phase and broad-phase pair finding with `Tasks::ParallelForRange`. Work is split into fixed-size chunks, each with its own output buffer, and the buffers are merged in chunk order, so results don't depend on the thread count (6.12).
3. Parallelize the solver with **graph coloring**: constraints of one color share no dynamic body, so a color is solved in parallel; constraints that don't fit any color go to an overflow set solved serially (the Box2D v3 approach).
4. Later, SIMD-wide constraint solving through `VectorMath`.

Contact and trigger events are buffered during the step and handed to gameplay **on the main thread after the step**. Gameplay callbacks never run on workers.

**D12. Continuous collision: speculative contacts first, then bullets.**
Speculative contacts within a small margin (about 2 cm plus how far the body can travel this step) are always on. Bodies flagged `bIsBullet` additionally get a time-of-impact sweep against static geometry.

**D13. Collision filtering with category and mask bits.**
Each shape gets 32-bit `CategoryBits` and `MaskBits`. Two shapes collide only if each one's category is in the other's mask. This is the Box2D model: simpler than Jolt's layer interfaces and enough for gameplay.

**D14. Unity-style engine components (decided).**
Collider components describe shape and material. An optional `FRigidBodyComponent` makes the actor dynamic or kinematic. An actor with colliders but no rigid body is a static body, and an actor with several colliders gets one body with a compound shape.
*Why:* the easiest model for game code, and it maps one actor to one body (which matches how `FScene` maps actors to transforms).

**D15. Cross-platform determinism from day one (decided).**
The simulation gives bit-identical results on Windows x64, macOS x64 and macOS on Apple silicon, for any thread count, any SIMD backend, and Debug or Release builds.
*How:* precise floating point without fused multiply-add (an engine-wide build setting), the physics module's own exact math instead of the C runtime and SIMD estimates, a fixed order for all parallel work, an explicit floating-point mode on every physics thread, and golden-hash tests on every platform from M0. Core's code stays unchanged. Details are in [6.12](#612-cross-platform-determinism).
*Why from day one:* one careless line (a `std::sin`, an unordered merge, a compiler flag) silently breaks determinism. Retrofitting it means hunting for those lines across the entire engine.
*Cost:* a few percent of physics speed (mostly from giving up fused multiply-add), a CPU cost in the rest of the engine from losing fast math, which M0 measures, and the discipline of following the rules in 6.12.

---

### 6. The Physics Module

#### 6.1 Folder layout

```
Runtime/Physics/
├── Module.lua                      -- ModuleBuildRules("Physics"), AddModules({ "Core" })
├── PreCompiled.h / PreCompiled.cpp
├── PhysicsModule.cpp               -- IMPLEMENT_ENGINE_MODULE(IModule, Physics)
├── PhysicsCore.h                   -- FPhysicsBodyID, EPhysicsMotionType, shared constants
├── PhysicsSettings.h/.cpp          -- console variables (Physics.*)
├── PhysicsScene.h/.cpp             -- public entry point
├── Math/
│   ├── PhysicsTransform.h          -- position + quaternion, compose and inverse
│   ├── MassProperties.h/.cpp       -- mass, center of mass, inertia; shifting and rotating tensors
│   ├── PhysicsMathHelpers.h        -- exact dot, length, normalize; closest points, skew matrices, bases
│   ├── DeterministicMath.h/.cpp    -- sin, cos, atan2 and friends from exact operations only (6.12)
│   └── Random.h                    -- PCG random generator for test scenes and tools
├── Shapes/
│   ├── PhysicsShape.h/.cpp         -- base class, EPhysicsShapeType, support function, bounds
│   ├── SphereShape.h/.cpp
│   ├── CapsuleShape.h/.cpp
│   ├── BoxShape.h/.cpp
│   ├── ConvexHullShape.h/.cpp      -- vertices, faces, edges (half-edge) for SAT
│   ├── CompoundShape.h/.cpp        -- child shapes + local transforms + internal BVH
│   ├── TriangleMeshShape.h/.cpp    -- triangles + BVH + active-edge flags
│   └── Cooking/
│       ├── ConvexHullBuilder.h/.cpp        -- QuickHull
│       ├── TriangleMeshBuilder.h/.cpp      -- BVH build (SAH), active edges, degenerate removal
│       └── ConvexDecomposition/            -- our own decomposer, see 6.11
│           ├── ConvexDecomposer.h/.cpp     -- public entry: settings, Decompose(), result
│           ├── VoxelGrid.h/.cpp            -- triangle-box voxelization, fill modes
│           ├── DistanceField.h/.cpp        -- 3D Euclidean distance transform (concavity metric)
│           ├── DecompositionPart.h/.cpp    -- voxel set, plane path, hull, error
│           ├── CuttingPlaneSearch.h/.cpp   -- candidate generation and scoring
│           ├── MeshClipper.h/.cpp          -- clip source triangles to a part for mesh-accurate hulls
│           ├── HullMerger.h/.cpp           -- adjacency graph, greedy merge
│           └── HullSimplifier.h/.cpp       -- cap vertices per hull
├── Collision/
│   ├── BroadPhase/
│   │   ├── DynamicAABBTree.h/.cpp
│   │   └── BroadPhase.h/.cpp       -- static and moving trees, moved buffer, pair set
│   ├── NarrowPhase/
│   │   ├── CollisionDispatch.h/.cpp        -- function table [EPhysicsShapeType][EPhysicsShapeType]
│   │   ├── ContactManifold.h               -- normal, up to 4 points, feature IDs
│   │   ├── ContactCache.h/.cpp             -- persistent pairs and manifolds across steps
│   │   ├── CollidePrimitives.cpp           -- sphere, capsule, box combinations
│   │   ├── CollideConvex.cpp               -- SAT for box and hull + clipping
│   │   ├── CollideTriangleMesh.cpp         -- convex vs mesh (mid phase + active edges)
│   │   ├── GJK.h/.cpp
│   │   └── EPA.h/.cpp
│   └── Queries/
│       ├── RayCast.h/.cpp
│       ├── ShapeCast.h/.cpp        -- conservative advancement / GJK raycast
│       └── Overlap.h/.cpp
├── Dynamics/
│   ├── BodyStorage.h/.cpp          -- SoA arrays, free list, generations, awake set
│   ├── ContactSolver.h/.cpp        -- soft-step contact constraints
│   ├── SoftConstraint.h            -- hertz/damping to bias and impulse scale
│   ├── ConstraintGraph.h/.cpp      -- graph coloring (M4)
│   ├── Islands.h/.cpp              -- persistent islands, sleep and wake
│   ├── ContinuousCollision.h/.cpp  -- bullet TOI
│   └── Joints/                     -- M6
├── Determinism/
│   ├── ScopedFPState.h             -- round to nearest, no flush-to-zero, set per physics task
│   └── PhysicsState.h/.cpp         -- SaveState, RestoreState, ComputeStateHash
└── Debug/
    ├── IPhysicsDebugRenderer.h     -- DrawLine / DrawTriangle / DrawText3D interface
    └── PhysicsDebugDraw.h/.cpp     -- walks the scene and emits primitives per flag
```

#### 6.2 Core types

```cpp
enum class EPhysicsMotionType : uint8
{
    Static,
    Kinematic,
    Dynamic,
};

struct FPhysicsBodyID
{
    static constexpr uint32 InvalidIndex = 0xFFFFFFFF;

    bool IsValid() const
    {
        return Index != InvalidIndex;
    }

    bool operator==(const FPhysicsBodyID& Other) const
    {
        return Index == Other.Index && Generation == Other.Generation;
    }

    uint32 Index      = InvalidIndex;
    uint32 Generation = 0;
};

struct FPhysicsTransform
{
    Vector3    Position;
    Quaternion Rotation;
};

struct FPhysicsMaterial
{
    float Friction    = 0.6f;
    float Restitution = 0.0f;

    /** Kilograms per cubic meter, used to compute mass when no mass override is given */
    float Density = 1000.0f;
};

struct FCollisionFilter
{
    uint32 CategoryBits = 0x00000001;
    uint32 MaskBits     = 0xFFFFFFFF;
};
```

#### 6.3 Shapes

```cpp
enum class EPhysicsShapeType : uint8
{
    Sphere,
    Capsule,
    Box,
    ConvexHull,
    Compound,
    TriangleMesh,
    Count,
};

class PHYSICS_API FPhysicsShape : public FRefCounted
{
public:
    EPhysicsShapeType GetType() const
    {
        return Type;
    }

    /** True for shapes GJK, SAT and the solver can treat as a single convex volume */
    bool IsConvex() const;

    /** Farthest point in a direction, excluding the convex radius (see ConvexRadius) */
    virtual Vector3 GetSupport(const Vector3& Direction) const = 0;

    virtual FAABB GetLocalBounds() const = 0;
    virtual FMassProperties GetMassProperties(float Density) const = 0;

protected:
    FPhysicsShape(EPhysicsShapeType InType, float InConvexRadius);

    EPhysicsShapeType Type;
    float             ConvexRadius;
};
```

The virtual `GetSupport` is used by GJK, EPA and queries. The hot narrow-phase paths for primitives call the concrete types directly through the dispatch table, so there are no per-pair virtual calls.

**Dispatch table coverage**, and when each pair arrives. "M1" means the primitive milestone and so on. A pair is registered once and flipped automatically for the reverse order.

|  | Sphere | Capsule | Box | Hull | Mesh |
| --- | --- | --- | --- | --- | --- |
| **Sphere** | M1 analytic | M1 analytic | M1 analytic | M3 GJK | M3 per-triangle |
| **Capsule** | | M1 analytic | M1 SAT + clip | M3 SAT/GJK | M3 per-triangle |
| **Box** | | | M1 SAT + clip | M3 SAT + clip | M3 per-triangle |
| **Hull** | | | | M3 SAT + clip | M3 per-triangle |
| **Mesh** | | | | | not supported (D9) |

Compound shapes don't appear in the table. The narrow phase expands a compound into child pairs first, using the compound's internal BVH, and each child pair then goes through the table.

**Cooking** runs once per source mesh, and the cooked result is cached (see [7.7](#77-mesh-collision-data)):
- `ConvexHullBuilder`: QuickHull (Gregorius GDC 2014). Merges coplanar faces, welds vertices, and caps the vertex count (default 64) so support functions stay cheap.
- `TriangleMeshBuilder`: removes degenerate triangles, welds vertices, builds a SAH BVH (4 triangles per leaf), and computes active-edge flags from adjacency and dihedral angle.
- `ConvexDecomposer`: our own approximate convex decomposition. It produces N convex hulls and wraps them in an `FCompoundShape`, running when meshes are imported or loaded, never per frame. Its design has its own section, [6.11](#611-custom-convex-decomposition).

#### 6.4 Body storage

Bodies live in `FBodyStorage`, with hot data in SoA arrays indexed by `FPhysicsBodyID::Index`:

| Hot (touched by the solver every substep) | Warm (touched once per step) | Cold |
| --- | --- | --- |
| linear and angular velocity | transform, previous transform | user data |
| inverse mass, world inverse inertia | shape ref, local center of mass, bounds | debug name |
| solver delta position and rotation | broad-phase proxy, island ID, sleep timer | |
| flags (awake, bullet, gravity scale) | material, filter | |

Destroyed slots go on a free list and their generation is bumped. A dense **awake-body list** lets integration and the solver iterate only bodies that need it.

#### 6.5 The step pipeline

One call to `FPhysicsScene::Step(FixedDeltaTime)`:

```
Step(dt)
 ├─ 1. Apply pending commands              (body adds and removes, teleports, kinematic targets)
 ├─ 2. Broad phase update                  (re-insert proxies that left their fat AABB,
 │                                          find new pairs for moved proxies)       [parallel: M4]
 ├─ 3. Narrow phase                        (update manifolds of all candidate pairs,
 │                                          match feature IDs, flag begin/end touch) [parallel: M4]
 ├─ 4. Update islands                      (link new touching pairs, split as needed)
 ├─ 5. Prepare constraints                 (anchors, effective masses, softness, friction bases)
 ├─ 6. Substep loop × N                    [per-color parallel: M4]
 │     ├─ integrate velocities             (gravity × scale, forces, damping)
 │     ├─ warm start
 │     ├─ solve contacts (soft, with bias)
 │     ├─ integrate positions              (track delta position and rotation for speculative separation)
 │     └─ relax contacts (soft, no bias)
 ├─ 7. Restitution pass
 ├─ 8. Store impulses                      (for the next step's warm start)
 ├─ 9. Finalize bodies                     (write transforms, compute AABBs, enlarge fat AABBs
 │                                          for movers, accumulate sleep timers)
 ├─10. Continuous collision                (TOI for bullets that crossed geometry)
 ├─11. Sleep                               (islands whose bodies all exceed the sleep time go to sleep)
 └─12. Emit events                         (begin/end contact, triggers, into the event buffers)
```

Starting values, all exposed as console variables:

| Setting | Default | Notes |
| --- | --- | --- |
| `Physics.TickRate` | 60 | Hz |
| `Physics.MaxStepsPerFrame` | 4 | Prevents the spiral of death |
| `Physics.Substeps` | 4 | Soft-step substeps per step |
| `Physics.ContactHertz` | 30 | Clamped to a quarter of the substep rate, which is roughly what Box2D v3 does |
| `Physics.ContactDampingRatio` | 10 | Heavily over-damped contacts, which don't bounce from position correction |
| `Physics.MaxContactPushSpeed` | 3 m/s | Caps how fast overlapping bodies are pushed apart |
| `Physics.LinearSlop` | 0.005 m | Allowed penetration, avoids jitter |
| `Physics.SpeculativeDistance` | 0.02 m | |
| `Physics.AABBMargin` | 0.1 m | Fat AABB margin |
| `Physics.Sleep.Time` | 0.5 s | |
| `Physics.Sleep.LinearThreshold` | 0.05 m/s | |
| `Physics.Sleep.AngularThreshold` | 2 deg/s | |
| `Physics.Interpolate` | 1 | Render interpolation on or off |
| `Physics.SingleThreaded` | 0 | For debugging. Results are identical either way |
| `Physics.Determinism.LogHashes` | 0 | Logs the state hash after every step (6.12) |

These numbers are starting points taken from what the reference engines use, and they will be tuned against our test scenes.

#### 6.6 Contacts and the contact cache

- A **pair key** is `(BodyA, BodyB, ChildA, ChildB)`, where the child indices identify sub-shapes of compounds or meshes. A triangle mesh produces one manifold per *body pair*, merged and reduced from its per-triangle contacts.
- A manifold holds at most **4 points**. When clipping produces more, we keep the deepest point and the three that maximize the contact area.
- Every point carries a **feature ID** (which face, edge or vertex of each shape produced it). Points that match across steps keep their accumulated normal and friction impulses, which is what warm starting needs.
- Each pair has a **touching flag**. A change of that flag produces the begin and end touch events and links or unlinks islands.

#### 6.7 Queries

All queries walk the broad-phase trees and reuse the narrow-phase math:

```cpp
struct FRayCastHit
{
    FPhysicsBodyID BodyID;
    Vector3        Position;
    Vector3        Normal;
    float          Fraction = 1.0f;
    uint32         ChildIndex = 0;
};

bool RayCast(const Vector3& Origin, const Vector3& Direction, float MaxDistance, const FCollisionFilter& Filter, FRayCastHit& OutHit) const;
bool ShapeCast(const FPhysicsShape& Shape, const FPhysicsTransform& Start, const Vector3& Translation, const FCollisionFilter& Filter, FShapeCastHit& OutHit) const;
void Overlap(const FPhysicsShape& Shape, const FPhysicsTransform& Transform, const FCollisionFilter& Filter, TArray<FPhysicsBodyID>& OutBodies) const;
```

Queries are read-only and safe to call from any thread *between* steps.

#### 6.8 Public API sketch

```cpp
struct FPhysicsBodyDesc
{
    FPhysicsTransform                Transform;
    TSharedRef<const FPhysicsShape>  Shape;
    EPhysicsMotionType               MotionType = EPhysicsMotionType::Static;
    FPhysicsMaterial                 Material;
    FCollisionFilter                 Filter;
    Vector3                          LinearVelocity;
    Vector3                          AngularVelocity;
    TOptional<float>                 MassOverride;
    float                            LinearDamping  = 0.0f;
    float                            AngularDamping = 0.05f;
    float                            GravityScale   = 1.0f;
    uint64                           UserData       = 0;
    bool                             bIsBullet      = false;
    bool                             bIsTrigger     = false;
    bool                             bAllowSleep    = true;
    bool                             bStartAwake    = true;
};

class PHYSICS_API FPhysicsScene
{
public:
    struct FSettings
    {
        Vector3 Gravity = Vector3(0.0f, -9.81f, 0.0f);
        int32   MaxBodies = 65536;
    };

public:
    FPhysicsScene(const FSettings& InSettings);
    ~FPhysicsScene();

    FPhysicsBodyID CreateBody(const FPhysicsBodyDesc& Desc);
    void DestroyBody(FPhysicsBodyID BodyID);

    /** Advance the simulation by one fixed step, running the configured number of substeps */
    void Step(float DeltaTime);

    /** Number of steps taken, the clock that deterministic inputs are tied to */
    uint64 GetStepIndex() const;

    /** Move a body instantly, no velocity is derived and touching bodies are woken */
    void SetBodyTransform(FPhysicsBodyID BodyID, const FPhysicsTransform& InTransform);

    /** Drive a kinematic body so that it reaches the target at the end of the next step */
    void MoveKinematic(FPhysicsBodyID BodyID, const FPhysicsTransform& TargetTransform, float DeltaTime);

    void SetLinearVelocity(FPhysicsBodyID BodyID, const Vector3& InVelocity);
    void SetAngularVelocity(FPhysicsBodyID BodyID, const Vector3& InVelocity);
    void AddForce(FPhysicsBodyID BodyID, const Vector3& Force);
    void AddForceAtPoint(FPhysicsBodyID BodyID, const Vector3& Force, const Vector3& WorldPoint);
    void AddTorque(FPhysicsBodyID BodyID, const Vector3& Torque);
    void AddImpulse(FPhysicsBodyID BodyID, const Vector3& Impulse);
    void AddImpulseAtPoint(FPhysicsBodyID BodyID, const Vector3& Impulse, const Vector3& WorldPoint);
    void WakeUp(FPhysicsBodyID BodyID);

    /** Replace a body's shape, for example when an asynchronous convex decomposition finishes */
    void SetBodyShape(FPhysicsBodyID BodyID, const TSharedRef<const FPhysicsShape>& InShape);

    /** World gravity, (0, -9.81, 0) by default. Games tune the feel here or with per-body gravity scale */
    void SetGravity(const Vector3& InGravity);

    FPhysicsTransform GetBodyTransform(FPhysicsBodyID BodyID) const;
    FPhysicsTransform GetInterpolatedTransform(FPhysicsBodyID BodyID, float Alpha) const;
    Vector3           GetLinearVelocity(FPhysicsBodyID BodyID) const;
    Vector3           GetAngularVelocity(FPhysicsBodyID BodyID) const;
    bool              IsAwake(FPhysicsBodyID BodyID) const;

    /** Bodies whose transform changed in the last step, so the engine only syncs those */
    TArrayView<const FPhysicsBodyID> GetMovedBodies() const;

    TArrayView<const FContactBeginEvent> GetContactBeginEvents() const;
    TArrayView<const FContactEndEvent>   GetContactEndEvents() const;
    TArrayView<const FTriggerEvent>      GetTriggerEvents() const;

    void DebugDraw(IPhysicsDebugRenderer& Renderer, EPhysicsDebugDrawFlags Flags) const;

    /** Everything that affects future steps, for rollback, replays and bug reports (6.12) */
    void SaveState(FPhysicsStateWriter& Writer) const;
    void RestoreState(FPhysicsStateReader& Reader);

    /** 64-bit hash of the simulation state, for determinism tests */
    uint64 ComputeStateHash() const;

    // RayCast, ShapeCast, Overlap as in 6.7

private:
    // Body storage, broad phase, contact cache, islands, solver, per-step stack allocator
};
```

Every call that changes state is queued and applied at the start of the next step, in call order (6.12, rule 5).

#### 6.9 Memory

- Persistent data (bodies, proxies, manifolds) lives in pooled arrays that grow geometrically and never shrink mid-play.
- Per-step data (constraint arrays, island work lists, per-chunk contact buffers) comes from an `FMemoryStack` that is reset at the start of every step. No heap allocation happens in steady state.
- Cooked shapes are allocated once and are immutable.

#### 6.10 Debug drawing and profiling

`IPhysicsDebugRenderer` is a tiny interface (`DrawLine`, `DrawTriangle`, `DrawPoint`) that the engine implements. `EPhysicsDebugDrawFlags` selects what is drawn: shapes (colored by awake, sleeping, static or kinematic), contact points and normals, fat AABBs, the broad-phase tree, islands, center of mass, and velocities.

Every pipeline stage is wrapped in `TRACE_SCOPE("Physics::NarrowPhase")` and similar, so stage timings show up in the existing frame profiler. Counters (bodies, awake bodies, pairs, contacts, islands) feed the editor stats panel.

#### 6.11 Custom convex decomposition

**Decision:** we write our own approximate convex decomposition instead of using V-HACD or CoACD. It is implemented from the published descriptions of those methods (see the primer's [How convex decomposition works](01-PhysicsPrimer.md#how-convex-decomposition-works) and its reading list), with no third-party code.

**Requirements:**
1. **Robust on real assets.** Imported OBJ and FBX meshes are often not watertight: holes, duplicate faces, separate pieces, flipped triangles. The decomposer must never crash and must always return something usable.
2. **Collision-accurate.** No hull may reach more than a set distance (default 1% of the mesh's size) into empty space. A ball must fall into a bowl, and a ray through a teapot handle must pass through.
3. **Few, simple hulls.** At most 32 hulls with at most 32 vertices each by default, because every hull costs time in the narrow phase.
4. **Deterministic.** The same mesh and settings must give bit-identical output on every platform and with any thread count, so results can be cached and bugs reproduced. Cooked shapes are part of the simulation's starting state, so this is also required for cross-platform determinism (6.12).
5. **Fast enough to run at load time on worker threads**, and cached so it runs once per mesh.

**Approach: voxel-guided splitting with mesh-accurate hulls.** The two published families have opposite strengths, and we combine them:

| | Voxel-based (V-HACD style) | Mesh-based (CoACD style) | **Ours** |
| --- | --- | --- | --- |
| Shape representation while cutting | Voxel grid | The triangles themselves | **Voxel grid** |
| Works on non-watertight meshes | Yes (fill modes) | Needs remeshing to a manifold first | **Yes** |
| Cutting | Trivial: sort voxels by plane side | Robust mesh clipping and hole capping, which is hard | **Trivial** |
| Hull accuracy | Blocky; V-HACD's "shrink wrap" projects hull vertices back onto the mesh | Exact | **Exact: hulls are built from the source triangles clipped to each piece** |
| Concavity metric | Volume error | Collision-aware distance (Hausdorff) | **Distance, from a precomputed distance field (cheap)** |
| Plane choice | Score many axis-aligned planes | Monte Carlo tree search (randomized) | **Scored axis-aligned, concavity-guided and PCA planes, optional deterministic beam search** |

```mermaid
flowchart TD
    A[Source mesh<br/>positions + indices] --> B[1. Prepare<br/>weld, remove degenerates,<br/>normalize, closed-mesh check]
    B --> C[2. Voxelize<br/>surface voxels, then fill the inside]
    C --> D[3. Distance field<br/>distance from every voxel<br/>to the nearest solid voxel]
    D --> E[4. Recursive splitting<br/>hull, measure concavity, cut, split<br/>disconnected pieces, repeat]
    E --> F[5. Mesh-accurate hulls<br/>clip source triangles to each piece]
    F --> G[6. Merge<br/>greedy, cheapest neighbor pair first]
    G --> H[7. Simplify<br/>cap vertices per hull]
    H --> I[8. Output<br/>FCompoundShape of FConvexHullShape]
```

**1. Prepare.** Weld vertices with a tolerance relative to the mesh bounds, remove degenerate and duplicate triangles, and scale the mesh into a unit box so the settings mean the same thing for a pebble and a building (the result is transformed back at the end). The mesh is **closed** if every edge is shared by exactly two triangles. That check picks the fill mode.

**2. Voxelize.** Choose grid dimensions from a voxel budget (default 250,000) following the mesh's aspect ratio. Mark **surface voxels** with an exact triangle-vs-box SAT test for every cell in each triangle's AABB, in parallel over triangles. Then fill the **inside** using one of three modes:
- `FloodFill`: flood the outside from the grid border. Everything not reached is solid. Exact for closed meshes.
- `RayVote`: for every voxel, count ray crossings along X, Y and Z and take the majority vote. This tolerates holes and leaks.
- `SurfaceOnly`: only surface voxels are solid. Used for open sheets and thin shells (a plane, a flag).
- `Auto` (the default) picks `FloodFill` for closed meshes, `RayVote` for open ones, and `SurfaceOnly` when the filled volume is close to zero.

**3. Distance field.** Compute an exact Euclidean distance transform over the grid (Felzenszwalb–Huttenlocher, separable and parallel per row): for every voxel, the distance to the nearest *solid* voxel of the whole mesh. This one field makes the concavity metric cheap for every hull we ever evaluate.

*Why distance to the whole mesh is the right metric:* for collision, a hull only "lies" where it covers **empty space**. A hull that pokes into a neighboring piece's solid is harmless, because that space is inside the real object anyway. So a hull's error is how far its surface reaches from any solid:

```
Concavity(Hull) = max over sample points s on the hull's faces of DistanceField(s)
```

Faces are sampled at voxel spacing, and the field is read with trilinear interpolation. A hull that closes over a mug's opening has sample points in the middle of the opening, far from any solid, so it gets a large error. Fully sealed internal voids never touch the hull surface and correctly cost nothing, since nothing can collide with them.

**4. Recursive splitting.** Starting from the whole solid as one piece, using a work queue that runs on the task graph:
1. **Split disconnected parts first.** Label 6-connected voxel components. Each component becomes its own piece. This is what turns a twice-cut torus into separate arcs.
2. **Build the piece's hull** from the corners of its boundary voxels (`ConvexHullBuilder`) and measure its concavity.
3. **Stop** if the concavity is at most `MaxConcavity`, the depth reaches `MaxDepth`, or the piece is smaller than a minimum volume.
4. **Choose a cutting plane** from three kinds of candidates:
   - *Axis-aligned slices* across the piece's extent on X, Y and Z, at a coarse stride, then refined around the best one.
   - *Concavity-guided planes:* the three axis planes through the worst sample point found in step 2, which is where the hull lies the most.
   - *PCA planes* (Balanced and High presets): planes across the main axes of the piece's voxel distribution, for diagonal parts such as a teapot spout.

   Each candidate is scored as `Concavity(left) + Concavity(right) + BalanceWeight × |Vol(left) − Vol(right)| / Vol(piece)`. Coarse scoring uses hulls of downsampled points, and candidates are scored in parallel. Ties are broken by candidate index so the result stays deterministic. The **High** preset adds a beam search that keeps the best 4 candidates and looks one cut further ahead, a deterministic stand-in for CoACD's tree search.
5. **Cut**: partition the voxels by the plane, record the plane on each child's *plane path*, and push both children back on the queue.

**5. Mesh-accurate hulls.** Voxel hulls are blocky and up to one voxel too large. For every final piece:
1. Its region is a convex cell: the mesh bounds intersected with the half-spaces on its plane path.
2. Clip every source triangle that overlaps the cell against the cell's planes (Sutherland–Hodgman), using the triangle BVH from `TriangleMeshBuilder` to find candidates quickly. The clipped polygon vertices include the points where the mesh crosses the cutting planes, which outline the flat "cap" of the cut.
3. If the piece came from a component split, keep only points within one voxel of that component's voxels.
4. The hull of those points is the piece's hull. It is exact to the source surface, which is the job V-HACD's shrink-wrap step approximates.
5. If fewer than four non-coplanar points remain (tiny or interior-only pieces), fall back to the voxel hull.

**6. Merge.** Cutting is greedy and over-splits. Build an adjacency graph between pieces whose voxels touch. Each edge's cost is the concavity of the hull of both pieces combined. Then, using a priority queue:
- First merge the cheapest pair, as long as the cost stays at or below `MaxConcavity`. These merges are free in accuracy.
- Then keep merging the cheapest pair until there are at most `MaxHulls` hulls. These trade the least accuracy possible.
After each merge, only the costs of the edges that touch the merged piece are recomputed.

**7. Simplify.** Cap each hull at `MaxVerticesPerHull` by **support-direction sampling**: take the support vertex for N evenly spread directions (a Fibonacci sphere, computed with the deterministic trigonometry from 6.12), build the hull of those vertices, and grow N until the cap is reached. This is deterministic, cheap and keeps the extreme points that matter for collision. The volume lost is recorded in the result statistics.

**8. Output.** Each hull becomes an `FConvexHullShape`, and together they form an `FCompoundShape`, transformed back from the unit box to mesh space.

```cpp
enum class EVoxelFillMode : uint8
{
    /** FloodFill for closed meshes, RayVote for open meshes, SurfaceOnly when nothing fills */
    Auto,

    /** Flood the outside from the grid border, everything not reached is solid. Needs a closed mesh */
    FloodFill,

    /** Majority vote of ray parity along the three axes, tolerates holes */
    RayVote,

    /** Only voxels touched by the surface are solid, for open sheets and thin shells */
    SurfaceOnly,
};

enum class EDecompositionQuality : uint8
{
    Fast,
    Balanced,
    High,
};

struct FConvexDecompositionSettings
{
    /** Upper bound on the number of hulls after merging */
    int32 MaxHulls = 32;

    /** Upper bound on vertices per hull, keeps support functions cheap */
    int32 MaxVerticesPerHull = 32;

    /** Approximate number of voxels used for the whole mesh */
    int32 VoxelBudget = 250000;

    /** Largest distance a hull may reach into empty space, as a fraction of the bounding-box diagonal */
    float MaxConcavity = 0.01f;

    /** Recursion limit for cutting */
    int32 MaxDepth = 12;

    EVoxelFillMode        FillMode = EVoxelFillMode::Auto;
    EDecompositionQuality Quality  = EDecompositionQuality::Balanced;

    /** Build hulls from clipped source triangles instead of voxel corners */
    bool bMeshAccurateHulls = true;
};

struct FConvexDecompositionResult
{
    TArray<TSharedRef<const FConvexHullShape>> Hulls;
    float                                      MaxConcavity    = 0.0f;
    float                                      VolumeLoss      = 0.0f;
    double                                     CookTimeSeconds = 0.0;
};

struct PHYSICS_API ConvexDecomposer
{
    static FConvexDecompositionResult Decompose(
        TArrayView<const Vector3>           Positions,
        TArrayView<const uint32>            Indices,
        const FConvexDecompositionSettings& Settings);
};
```

**Quality presets:**

| Preset | Coarse slices per axis | Concavity-guided planes | PCA planes | Lookahead |
| --- | --- | --- | --- | --- |
| Fast | 8 | Yes | No | None |
| Balanced (default) | 16 | Yes | Yes | None |
| High | 32 | Yes | Yes | Beam of 4, one cut ahead |

**Threading, caching and fallbacks:**
- Every stage except the merge loop runs in parallel through `Tasks::ParallelFor` (voxelization per triangle batch, the distance transform per row, plane scoring per candidate, sibling pieces as separate tasks). The merge loop is serial but computes its edge costs in parallel batches. All reductions break ties by index, so threading never changes the output.
- The cache key is a hash of the welded positions, the indices, the settings and a `CONVEX_DECOMPOSER_VERSION` constant. Results are cached in memory on `FMesh` first, and later stored as an extra chunk in the `.dxrmesh` cache (see [7.7](#77-mesh-collision-data)).
- While a decomposition is still cooking, the body uses the mesh's single convex hull. The engine swaps in the compound with `FPhysicsScene::SetBodyShape` when the task completes. That swap depends on timing, so deterministic play waits for cooking instead (6.12, rule 4).
- If the input is degenerate (flat, empty, or no solid even with `SurfaceOnly`), the decomposer returns the single convex hull of the vertices and logs a warning. It never fails without returning a shape.
- Performance targets to measure against (Balanced, 8 cores): under 50 ms for a 2,000-triangle prop and under 1 s for a 50,000-triangle model. High may take several seconds and is meant for offline cooking.

**Debugging:** `Physics.DebugDraw.Decomposition` draws each hull of a compound in its own color. A console command, `Physics.Decompose.Debug <MeshName>`, re-runs the decomposer on a mesh with logging and can draw the voxel grid and the worst concavity point of each piece. This is essential for tuning.

#### 6.12 Cross-platform determinism

The primer's [section 13](01-PhysicsPrimer.md#13-determinism-same-inputs-same-results-every-machine) explains why computers disagree about floating-point math. This section lists the rules the physics library follows so that ours don't.

**The guarantee.** Two `FPhysicsScene`s that start from the same state, use the same settings and receive the same commands before the same step numbers hold bit-identical state after every step, and report the same events in the same order. That holds:
- on Windows and macOS, with x64 (Intel and AMD) and ARM64 (Apple silicon) CPUs;
- with any number of worker threads, including `Physics.SingleThreaded 1`;
- with every SIMD backend `VectorMath` can be built with, in Debug and Release builds.

It does not cover:
- **Render interpolation.** The blend factor comes from the frame clock, so interpolated transforms are for display only.
- **Different physics versions.** `PHYSICS_DETERMINISM_VERSION` changes whenever results change on purpose. Replays and network sessions record it and refuse to mix versions.
- **Game code that produces its inputs non-deterministically.** Rule 5 says what a lockstep or replay-based game must do.

**Rule 1: Precise floating point, with no fused multiply-add.**
- The engine-wide default in `BuildTool_Rule.lua` changes from `FloatingPoint = "Fast"` to `"Default"`, which means `/fp:precise` on MSVC and no `-ffast-math` on Clang. `"Strict"` isn't needed: precise floating point already gives exact IEEE results, and strict mode is slower on MSVC.
- Clang also gets `-ffp-contract=off`, so `a * b + c` is never fused into one instruction. MSVC's `/fp:precise` doesn't fuse unless `/fp:contract` is given (Visual Studio 2022 and later).
- *Why engine-wide and not only the Physics module:* inline Core functions, such as the `Vector3` operators, are compiled into every module that uses them, with that module's flags. In a `--monolithic` build the linker keeps one arbitrary copy of each inline function, and on macOS the dynamic linker can also merge them across modules. Physics could end up running a fast-math copy that was compiled for another module. Game code that computes forces and velocities for a lockstep game also needs precise math.
- This changes a build setting, not code in other modules. M0 measures its CPU cost on the Sandbox before it lands.

**Rule 2: Physics uses only exact math.** IEEE 754 defines `+ − × ÷` and square root exactly, so those give identical results everywhere. Everything else comes from the Physics module itself, in `Physics/Math`, so Core's code doesn't change:
- **Own trigonometry:** `Sin`, `Cos`, `SinCos`, `Tan`, `Asin`, `Acos`, `Atan`, `Atan2`, `Exp` and `Log` in `DeterministicMath`, built from range reduction and fixed polynomials using only the exact operations, accurate to about 2 units in the last place. Physics never calls the C runtime (`::sinf`, `std::sin`) or Core's `Math::Sin`, which forwards to it.
- **Exact vector helpers:** `Dot`, `Length`, `Normalize` and `Cross` with one fixed order of operations, `(X + Y) + Z`, and a real square root and division. Physics doesn't call Core's SIMD normalize paths, which use the `rsqrt` estimate, or the SSE4.1 dot product, which uses `_mm_dp_ps`.
- **Plain per-component operators** on `Vector3`, `Vector4` and `Quaternion` are fine, because adding or multiplying a single lane is exact in every backend.
- **Euler angles to quaternions**, for actor rotations, also go through the deterministic trigonometry. `FWorldPhysics` calls the physics version instead of `Quaternion::FromEuler`.
- **Banned in physics code:** `std::fma` and FMA intrinsics, and the `<random>` distributions, which each standard library implements differently. Test scenes use the PCG generator in `Physics/Math/Random.h`.
- When the wide SIMD solver arrives in M4, every wide function is tested against its scalar version for bit-identical output, on every backend.

Fixing Core's approximations for the whole engine (exact normalize, one summation order in every backend, a deterministic `Math::Sin`) would be a good change on its own, but it's not part of this plan. If it happens, physics can drop its private copies.

**Rule 3: One floating-point mode on every physics thread.**
- Every physics task, on the main thread and on the workers, starts with an `FScopedPhysicsFPState` guard. It sets rounding to nearest and **turns flush-to-zero off** (FTZ and DAZ in the MXCSR register on x64, FZ in the FPCR register on ARM64). It restores the previous mode when the task ends, so the rest of the engine is unaffected.
- *Why denormals stay on:* with flush-to-zero on, x64 and ARM decide that a result is "tiny" at different moments (after rounding on x64, before rounding on ARM), so they flush different numbers to zero. With flushing off, both follow IEEE exactly.
- *Cost:* arithmetic on denormals can be slow on x64. The solver avoids producing them by snapping values below a tiny threshold to zero with explicit comparisons, which are deterministic.
- Debug builds assert the mode at the start of every stage, in case a library changed it.

**Rule 4: A fixed order for everything.**
- **No pointer order and no hash order.** Memory addresses differ between runs, so physics never sorts, hashes or iterates by pointer. Hash maps are only used for lookups, never for iteration that affects results. All iteration goes over dense arrays in ID order.
- **Deterministic IDs.** The body free list is last-in, first-out, so the same sequence of creates and destroys always gives the same IDs. `FWorldPhysics` creates bodies in the order the world registers actors.
- **Parallel work in fixed chunks, merged in chunk order.** Parallel stages split their items into fixed-size chunks (for example 64 pairs) regardless of the thread count. Each chunk writes to its own output buffer, and the buffers are merged in chunk order. Nothing is merged "first come, first served".
- **Sorted keys.** New broad-phase pairs, contact events and trigger events are sorted by their key `(BodyA, BodyB, ChildA, ChildB)`. Keys are unique, so it doesn't matter that the sort is not stable.
- **Graph coloring in constraint-ID order.** Colors are assigned by walking the constraints in ID order. Constraints of one color share no dynamic body, so solving them in parallel gives the same result in any order. The overflow set is solved serially, in ID order.
- **Islands:** when two islands merge, the one with the lower ID survives. Splits happen at a fixed point in the step.
- **Decisions depend on the step number, never on the clock.** For example, the broad-phase tree is rebalanced every N steps, not "when a background job finishes".
- **Shape swaps at known steps.** The asynchronous swap from a single hull to the finished convex decomposition (6.11) depends on timing. In deterministic play, `BeginPlay` waits until every decomposition is cooked or loaded from the cache, and a body created during play waits for its cooked shape.

**Rule 5: Inputs arrive at step boundaries.**
- Every `FPhysicsScene` call that changes state (create, destroy, teleport, velocity, force, impulse, gravity) is queued as a command and applied at the start of the next step, in call order (stage 1 of the pipeline in 6.5).
- `GetStepIndex()` counts the steps taken. A game that needs determinism ties its inputs to step numbers, not frames: frame times differ between machines, so the number of steps per frame does too.
- Gameplay that drives physics deterministically runs in the **fixed-step event** that `FWorldPhysics` raises before every step (7.4). Forces applied from the variable-rate `Tick` depend on the frame rate.
- That code reads the exact physics state from `FRigidBodyComponent`, never the actor transform, which holds the interpolated display transform.
- Moving an actor from `Tick` (picked up by the `Version` check in 7.5) is a non-deterministic input, because it lands on whichever step comes next on that machine. That's fine in the editor and in games that don't need determinism.

**Rule 6: Snapshots and state hashes.**
- `SaveState` writes everything that affects future steps: the step index and settings, every body (transform, velocities, accumulated forces, flags, sleep timer, fat AABB), the ID allocator, the contact cache (pairs, manifold points with their feature IDs and accumulated impulses, touching flags), the islands and the pending commands. Shapes are referenced by the hash of their cooked data, not copied.
- `RestoreState` loads it. Saving, restoring and continuing gives exactly the same result as never stopping. Rollback networking and replays build on this.
- `ComputeStateHash` returns a 64-bit hash of the same state, walked in ID order. Tests compare hashes, and `Physics.Determinism.LogHashes 1` logs the hash after every step.
- **Finding a determinism bug:** run the same scene on two machines with hash logging on, compare the logs to find the first step that differs, then dump that step's full state on both machines with `Physics.Determinism.DumpState <Step>` and compare them body by body.

**Rule 7: Cooking is deterministic too.** QuickHull, the BVH builder and the convex decomposer follow the same rules, so every platform cooks identical bytes from the same mesh. Each cooked shape stores a hash of its data, which is part of the state hash and is checked by tests. A difference then shows up as a cooking bug, instead of as a mysterious divergence 1,000 steps later.

**What it costs:**

| Item | Cost |
| --- | --- |
| No fused multiply-add | A few percent of solver speed |
| Precise instead of fast floating point, engine-wide | To be measured in M0. Most of the engine's CPU time isn't spent on floating-point math, so we expect it to be small |
| Real square root and division instead of estimates | A few cycles per normalize |
| Own trigonometry | About the same speed as the C runtime's |
| Fixed chunks and sorted merges | Small, because only new pairs and events are sorted |
| Denormals kept | Rare slow cases, avoided by snapping tiny values to zero |

---

### 7. Engine Integration

**Every change outside `Runtime/Physics`.** The plan keeps these to what is needed to use physics in the engine at all. Most of them are new files, not edits to existing code.

| Where | Change | Why | Milestone |
| --- | --- | --- | --- |
| Build script (`BuildTool_Rule.lua`) | Default floating point changes from fast to precise, and Clang gets `-ffp-contract=off` | Cross-platform determinism ([6.12](#612-cross-platform-determinism), rule 1) | M0 |
| `Engine` | New files: `FWorldPhysics`, the collider components and `FRigidBodyComponent` | The bridge between actors and bodies | M0, M1 |
| `Engine` | `FWorld` owns `FWorldPhysics` and calls it from `Tick`. `FActorComponent` gains `OnRegister` and `OnUnregister` | Bodies follow their actors in and out of the world (7.3, 7.4) | M0 |
| `Engine` | `FActorTransform::SetTranslationRotation` | Fast write-back for thousands of bodies (7.5) | M0 |
| `Engine` | `FMesh` keeps a CPU copy of positions and indices and caches cooked shapes | Mesh and hull colliders need CPU geometry (7.7) | M3 |
| `Renderer`, `RendererCore` | A generic debug line list in `FSceneRenderPacket`, drawn by `FDebugRenderer` | Seeing shapes and contacts is essential for debugging (7.8) | M1 |
| `Editor` | Physics settings in the properties panel, counters in the stats panel | Convenience (7.9) | Optional, any time after M1 |
| `Sandbox` | Projectiles become rigid bodies, plus test commands | Something to see and test (7.10) | M1 onward |
| `Core` | **No code changes** | Physics brings its own exact math (6.12, rule 2) | |

#### 7.1 Ownership

```
FWorld
 └── FWorldPhysics            (new, Engine/World/WorldPhysics.h)
      ├── FPhysicsScene       (Physics module)
      ├── actor ↔ body map, sync bookkeeping
      └── fixed-step accumulator, event dispatch
```

`FWorld` creates `FWorldPhysics` in its constructor and destroys it before deleting actors. `Engine` adds `"Physics"` to `AddModules` in `Runtime/Engine/Module.lua`.

#### 7.2 Components

New files go in `Runtime/Engine/World/Components/`.

```cpp
class ENGINE_API FColliderComponent : public FActorComponent
{
public:
    FOBJECT_DECLARE_CLASS(FColliderComponent, FActorComponent);

    FColliderComponent(const FObjectInitializer& ObjectInitializer);

    void SetLocalTransform(const Vector3& InOffset, const Quaternion& InRotation);
    void SetMaterial(const FPhysicsMaterial& InMaterial);
    void SetCollisionFilter(const FCollisionFilter& InFilter);
    void SetTrigger(bool bInIsTrigger);

    /** Builds the physics shape for this collider, with the owner's scale baked in */
    virtual TSharedRef<const FPhysicsShape> CreateShape(const Vector3& OwnerScale) const = 0;

protected:
    Vector3          LocalOffset;
    Quaternion       LocalRotation;
    FPhysicsMaterial Material;
    FCollisionFilter Filter;
    bool             bIsTrigger = false;
};

class ENGINE_API FSphereColliderComponent  : public FColliderComponent { float   Radius;      };
class ENGINE_API FBoxColliderComponent     : public FColliderComponent { Vector3 HalfExtents; };
class ENGINE_API FCapsuleColliderComponent : public FColliderComponent { float   Radius, HalfHeight; };

enum class ETriangleMeshUsage : uint8
{
    /** TriangleMesh for static and kinematic bodies, ConvexDecomposition for dynamic bodies */
    Auto,
    TriangleMesh,
    ConvexDecomposition,
    ConvexHull,
};

class ENGINE_API FMeshColliderComponent : public FColliderComponent
{
public:
    /** Uses the mesh of the owner's FStaticMeshComponent when no mesh is set explicitly */
    void SetMesh(const TSharedPtr<FMesh>& InMesh);
    void SetUsage(ETriangleMeshUsage InUsage);
};

class ENGINE_API FRigidBodyComponent : public FActorComponent
{
public:
    FOBJECT_DECLARE_CLASS(FRigidBodyComponent, FActorComponent);

    void SetMotionType(EPhysicsMotionType InMotionType);
    void SetMass(float InMass);
    void SetGravityScale(float InGravityScale);
    void SetDamping(float InLinearDamping, float InAngularDamping);
    void SetBullet(bool bInIsBullet);

    void AddForce(const Vector3& Force);
    void AddImpulse(const Vector3& Impulse);
    void AddImpulseAtPoint(const Vector3& Impulse, const Vector3& WorldPoint);
    void SetLinearVelocity(const Vector3& InVelocity);
    Vector3 GetLinearVelocity() const;
    void WakeUp();
};
```

Members are abbreviated above. The final headers follow the full class layout rules in `CodeStandard.md`.

**Convenience for game code:**

- `FMeshColliderComponent` with no explicit mesh picks up the actor's `FStaticMeshComponent` mesh. "Make this static mesh solid" is then one line of code.
- A helper `PhysicsHelpers::AddFittedCollider(FActor*, EFitShape)` fits a sphere, box or capsule to the mesh AABB, for quick prototyping.

#### 7.3 Registration lifecycle

Today registration is done with type casts in three places (`FWorld::AddActor`, `FWorld::RemoveActor`, `FActor::AddComponent`/`RemoveComponent`). Rather than add physics casts next to each of them, we propose a **generic hook** on `FActorComponent`:

```cpp
/** Called when the component enters a world, either added to an actor already in one, or its actor joins one */
virtual void OnRegister(FWorld* InWorld) { }

/** Called before the component leaves the world, mirrors OnRegister */
virtual void OnUnregister(FWorld* InWorld) { }
```

Physics components implement these to tell `FWorldPhysics` that the actor's body needs (re)building. `FWorldPhysics` **batches** rebuilds: adding three colliders to one actor in the same frame produces one body with one compound shape, built during sync-in. The existing `FSceneComponent` casts can move onto the same hook later. That is optional and not part of the physics work.

#### 7.4 The new world tick

```cpp
void FWorld::Tick(float DeltaTime)
{
    // 1. Game logic (pre-physics). May set velocities, add forces, move kinematic actors, spawn and destroy.
    TickActors(DeltaTime);

    // 2-5. Only while playing. Paused and editing worlds keep bodies but do not step.
    if (IsPlaying())
    {
        WorldPhysics->Tick(DeltaTime);
    }

    // 6. Deferred destruction, which also removes bodies.
    FlushPendingDestroyActors();

    // 7. Camera last, so a camera attached to a simulated actor sees this frame's transform.
    UpdateActiveCamera();
}

void FWorldPhysics::Tick(float DeltaTime)
{
    SyncIn();                 // rebuild dirty bodies, push teleports and kinematic targets
    RunFixedSteps(DeltaTime); // accumulator loop calling PhysicsScene->Step(FixedDeltaTime)
    SyncOut();                // write (interpolated) transforms of moved bodies back to actors
    DispatchEvents();         // contact and trigger events to components and actors, on the main thread
}

void FWorldPhysics::RunFixedSteps(float DeltaTime)
{
    Accumulator += DeltaTime;

    int32 NumSteps = 0;
    while (Accumulator >= FixedDeltaTime && NumSteps < MaxStepsPerFrame)
    {
        // Deterministic gameplay applies its inputs here, tied to the step index
        OnFixedStepEvent.Broadcast(FixedDeltaTime, PhysicsScene->GetStepIndex());

        PhysicsScene->Step(FixedDeltaTime);
        Accumulator -= FixedDeltaTime;
        NumSteps++;
    }

    // Drop the time we could not catch up on, instead of falling further behind every frame
    if (NumSteps == MaxStepsPerFrame)
    {
        Accumulator = Math::Min(Accumulator, FixedDeltaTime);
    }

    InterpolationAlpha = Accumulator / FixedDeltaTime;
}
```

**The fixed-step event** (`DECLARE_EVENT(FOnFixedStepEvent, FWorldPhysics, float, uint64)`) gives gameplay a fixed-rate tick without adding a new tick phase to every actor. A component subscribes in `Start` and unsubscribes in `EndPlay`. Code that must be deterministic runs there: forces, impulses, kinematic targets, and spawning bodies. It reads the exact state from `FRigidBodyComponent` and never reads actor transforms, which hold the interpolated display state (6.12, rule 5).

A post-physics tick for actors (`TickPostPhysics`) can be added later if gameplay needs to react to the new transforms in the same frame.

#### 7.5 Transform synchronization

This is the subtle part, so here are the precise rules.

**Physics to actor (SyncOut).** For each body in `GetMovedBodies()` (plus every interpolated awake body while interpolation is on):
1. Compute the transform to show: `GetInterpolatedTransform(Body, Alpha)`, or the current transform when interpolation is off.
2. Convert it to the actor's world matrix: `Scale × Rotation(quaternion) × Translation`. The scale is the actor's own, unchanged. Physics never alters scale.
3. Write it with `Actor->SetWorldTransformMatrix(...)`, which also handles actors attached to a parent.
4. Remember `SyncedVersion = Actor->GetTransform().GetVersion()`.

**Actor to physics (SyncIn).** For each tracked actor whose `GetTransform().GetVersion() != SyncedVersion`, gameplay or the editor moved it:
- **Static** body: teleport it, and wake touching bodies.
- **Kinematic** body: `MoveKinematic(target)`, so it pushes things along with a real velocity.
- **Dynamic** body: teleport it. Velocity is kept unless gameplay also set it.
- If the actor's **scale** changed, rebuild the shape (cheap for primitives; cooked meshes are re-scaled through a scaled wrapper, not re-cooked).

This version check reuses the existing `FActorTransform::Version` counter, so gameplay code needs no special "physics-aware" API.

**Engine changes needed for SyncOut:**
- `FActorTransform::SetFromMatrix` decomposes the matrix back into Euler angles through a quaternion, which works but is wasteful for thousands of bodies per frame. Add `FActorTransform::SetTranslationRotation(const Vector3&, const Quaternion&)`, which stores the Euler angles from `Quaternion::ToEuler()` and builds the matrix from the quaternion directly.
- **Convention check:** `FActorTransform` builds its rotation with `Matrix4::RotationRollPitchYaw(Euler)`. Physics converts with its own deterministic version of `Quaternion::FromEuler(Euler)` (6.12, rule 2). A unit test must prove the two produce the same rotation for arbitrary angles before anything else relies on it.

**Interpolation caveat.** With interpolation on, the actor transform lags the true physics state by up to one step (16.7 ms). Gameplay that needs the exact simulated state reads it from `FRigidBodyComponent`, not from the actor.

**Determinism caveat.** A transform written from `Tick` reaches physics at the next step on that machine, and frame timing differs between machines, so SyncIn teleports are non-deterministic inputs. That's fine in the editor and in games that don't need determinism. Deterministic games move bodies from the fixed-step event instead (7.4).

#### 7.6 Play, Pause and Stop

| Event | Physics behavior |
| --- | --- |
| **Editing** | Bodies exist (so editor raycasts and picking can use them later) but are never stepped. Moving actors with the gizmo just teleports their bodies through SyncIn. |
| **BeginPlay** | `FWorldPhysics::OnBeginPlay`: reset the accumulator, read every body's transform from its actor, zero velocities and then apply the components' initial velocities, wake everything with `bStartAwake`, clear contacts and events. |
| **Paused** | Not stepped. State is kept exactly. |
| **EndPlay** | `FWorldPhysics::OnEndPlay`: zero velocities and clear contacts. The editor then restores the `FWorldSnapshot`, and the next SyncIn sees the changed transform versions and teleports the bodies back. |

Actors spawned during play (projectiles) are removed when their actors are destroyed, which goes through `OnUnregister`.

#### 7.7 Mesh collision data

`FMesh` currently discards CPU geometry after upload. The plan:

1. **M3 (runtime cooking):** `FMesh::Initialize` keeps a compact **collision source**: positions as `Vector3`, read from either `Vertices` or the packed position stream, plus `uint32` indices, in a new `FMeshCollisionSource` member. That costs 12 bytes per vertex plus 4 bytes per index. A `bKeepCollisionData` flag on creation (default on) lets render-only meshes opt out.
2. **Lazy cooked shapes, cached on the mesh:** `FMesh::GetOrCreateCollisionShape(ETriangleMeshUsage)` cooks on first request and caches the `TSharedRef<const FPhysicsShape>` on the mesh. Every actor using that mesh shares the same cooked shape.
3. **Later (offline cooking):** store the cooked hull, decomposition and BVH data in the `.dxrmesh` cache as an extra chunk, so loading skips cooking. The CPU collision source can then be dropped.

Convex decomposition is slow (seconds for complex meshes), so it must never run on the main thread mid-game. From M3b it runs as a task (`Tasks::Launch`) at load time, and a body uses the single convex hull until its decomposition is ready ([6.11](#611-custom-convex-decomposition)).

#### 7.8 Debug visualization

1. Add a generic **debug line list** to the per-frame handoff: `TArray<FDebugLine> DebugLines` (and later triangles) in `FSceneRenderPacket` (`Runtime/RendererCore/Interfaces/IRendererModule.h`).
2. `FDebugRenderer` already has line-list pipeline states. Add a pass that draws the packet's lines, depth-tested with an optional "always on top" variant.
3. `Engine` implements `IPhysicsDebugRenderer` by appending to that list, and `FWorldPhysics` calls `PhysicsScene->DebugDraw(...)` when any `Physics.DebugDraw.*` variable is set.

This line list is useful well beyond physics (AI paths, gizmos, bounds), which is a good reason to build it as a general renderer feature.

#### 7.9 Editor

- The properties panel shows collider and rigid-body settings (`EditorPropertiesPanel`).
- The stats panel shows the physics counters. The frame profiler shows the stage timings for free through `TRACE_SCOPE`.
- Editor click-picking can later use physics raycasts instead of the GPU picking readback, for actors with colliders. Optional.

#### 7.10 Sandbox

- Projectiles: replace `FKinematicMovementComponent` with a `FSphereColliderComponent` and an `FRigidBodyComponent` (flagged as a bullet, with an initial velocity from the camera). World gravity stays at the default −9.81; a gravity scale of about 2 on the projectiles keeps today's −20 feel if wanted. The existing despawn-below-Y behavior moves into a small Sandbox component or a "kill plane" world setting.
- The scene floor and props get colliders (static mesh colliders using the triangle mesh, and primitives where they fit).
- Stress tests, as console commands:
  - `Physics.Test.Pyramid <BaseSize>`: a box pyramid, a stability test.
  - `Physics.Test.Rain <Count>`: spawns N random primitives above the floor, a broad-phase and sleeping test.
  - `Physics.Test.Wall <Width> <Height>`: a brick wall to shoot at, a warm-starting and CCD test.

---

### 8. Later: Work Outside This Plan

These features are **not part of the plan**. Each one needs another engine system to exist or grow first, and this plan only covers what the physics module can deliver with the small engine changes listed at the start of section 7. They are listed here so that v1 is designed not to block them. Each would get its own plan when its prerequisites exist.

| Feature | Waits on | Technique ([primer section 12](01-PhysicsPrimer.md#12-beyond-rigid-bodies-ragdolls-cloth-hair-water)) |
| --- | --- | --- |
| Ragdolls | Skeletal animation and skinned meshes in the engine | Rigid bodies plus the M6 joints, a capsule per bone, driven from the skeleton |
| Cloth, ropes and soft bodies | Renderer support for meshes whose vertices change every frame, and animation for cloth on characters | XPBD particles and constraints, on the CPU first |
| Buoyancy and water | A water surface that the renderer draws and physics can sample | Buoyancy forces from the submerged volume, height-field waves |
| Particle fluids | GPU compute simulation and a collider buffer in the renderer | Position Based Fluids with a spatial-hash neighbor search |
| Hair | Skinned characters and GPU compute simulation | Guide strands simulated on the GPU, interpolated into render strands |
| Height-field terrain | A terrain system | A height-field shape in the dispatch table |

**How v1 keeps these possible.** None of this is extra work; it's how v1 is organized anyway:
1. **The collision layer is independent of the solver.** Shapes, the broad phase and queries live under `Physics/Shapes` and `Physics/Collision` and never reach into `Physics/Dynamics`. Cloth and particle solvers can query colliders through the same interface.
2. **The step is a pipeline of stages.** `FPhysicsScene::Step` is a list of stages, which can later become a list of systems run in order inside each step:
   ```cpp
   struct IPhysicsSystem
   {
       virtual ~IPhysicsSystem() = default;

       virtual void PreStep(FPhysicsStepContext& Context) = 0;
       virtual void Step(FPhysicsStepContext& Context) = 0;
       virtual void PostStep(FPhysicsStepContext& Context) = 0;
   };
   ```
   The rigid-body code would become the first system (`FRigidBodySystem`) only once a second system exists.
3. **Constraints are generic in the solver.** Contacts are the first constraint type, and the M6 joints join the same solver. Ragdolls are then rigid bodies plus joints.
4. **No assumption that bodies are only rigid.** Body IDs, events and filters are generic, so particle groups and cloth objects could reuse the filtering and event plumbing.
5. **GPU systems stay visual-only.** If GPU hair or fluids come later, `FPhysicsScene` can export a compact list of primitive colliders per frame for the renderer to upload. GPU results can't be bit-identical across vendors, so they never feed back into gameplay (6.12).

**Suggested order**, once the prerequisites exist: ragdolls (after animation), ropes and cloth, buoyancy and water, particle fluids, then hair.

---

### 9. Testing and Benchmarks

A new test target, **`Tests/Physics/Physics-Tests`** (a console app depending on `Core`, `Physics` and `TestCommon`), is registered in `Tests/build.lua`. It runs headless.

**Unit tests:**
- Math: mass properties of each shape against analytic formulas, shifting the inertia tensor (parallel axis theorem), the quaternion integration step, and the Euler convention test from [7.5](#75-transform-synchronization).
- Deterministic math: `DeterministicMath` against the C runtime for accuracy (within about 2 units in the last place over the whole input range), and against a table of golden outputs for bit-identical results on every platform.
- Collision: each dispatch pair in known configurations (separated, touching, deep overlap, edge cases such as parallel capsules or box edge-edge), GJK and EPA against analytic results, raycasts against every shape, and the BVH against brute force on random scenes.
- Cooking: QuickHull on random point clouds (every input point lies inside or on the hull; the hull satisfies Euler's formula V − E + F = 2), plus active-edge classification on simple meshes.
- Convex decomposition:
  - Convex inputs (`MeshFactory` cube, sphere, cone, cylinder, capsule) produce exactly **one** hull.
  - A procedural L shape and U shape produce 2 and 3 hulls. A torus produces a closed ring of hulls.
  - **Coverage:** every sample point on the source surface lies inside some hull, within one voxel.
  - **Tightness:** no hull reaches more than `MaxConcavity` into empty space (checked against an independent brute-force distance to the mesh).
  - **Behavior:** a ball dropped into a procedural bowl ends up resting *inside* it. A raycast through the teapot handle's opening misses.
  - **Robustness:** open meshes (a `MeshFactory` plane), duplicate faces, flipped triangles and disconnected pieces all return a valid compound without crashing.
  - **Determinism:** single-threaded and multithreaded runs produce identical bytes, and the cooked-data hash of each test mesh matches its golden value on every platform.
  - Benchmarks per quality preset on the engine's own assets.

**Scenario tests**, with pass and fail criteria:

| Scenario | Pass criteria |
| --- | --- |
| Sphere resting on a plane | Drift under 1 mm and asleep within 1 s |
| Stack of 10 boxes | Stands for 10 s, top box drift under 1 cm |
| Pyramid with a base of 20 | Stable for 10 s |
| Bounce with restitution 0.5 | Rebound height 25% ±2% of the drop height |
| Box on a slope with μ = 0.5 | Stays put below 26.5°, slides above (`atan(μ)`) |
| Bullet sphere at 300 m/s vs a 5 cm wall | Never tunnels |
| Sleep and wake | A settled pile sleeps; a dropped box wakes only its island |

**Determinism tests**, from M0, growing with every milestone:
- A set of recorded scenes (falling bodies in M0, then stacks, piles, meshes and joints as they arrive) runs a fixed number of steps with scripted inputs applied at fixed step numbers. The final state hash is compared against a **golden hash** stored in the repository.
- Every cell of this matrix must produce the same hash:

  | Platform | Builds | Worker threads | SIMD backends |
  | --- | --- | --- | --- |
  | Windows x64 | Debug, Release | 1, 4, all | Scalar, SSE2, SSE4.2 |
  | macOS ARM64 (Apple silicon) | Debug, Release | 1, 4, all | Scalar, NEON |
  | macOS x64 | Release | all | SSE4.2 |

- Save at step 500, restore and continue to step 1,000: the hash equals an uninterrupted run's.
- A golden hash only changes together with `PHYSICS_DETERMINISM_VERSION`, in the same commit, with the reason in the commit message.
- The matrix runs on Windows and macOS before every merge, and in CI once the project has it. Every milestone's exit criteria include it.

**Benchmarks** (in the style of `Core-Benchmarks`, using `TestCommon/Benchmark.h`): 1k, 5k and 10k random primitives raining into a pile, a large pyramid, and a convex-hull pile on a triangle-mesh floor. Each reports ms per step per stage, so regressions are visible.

---

### 10. Milestones

Each milestone ends with something you can *see* in the Sandbox and tests that lock it in. The performance targets are goals to measure against, on a recent desktop CPU at the 60 Hz step. From M0 on, every milestone's exit also requires the determinism matrix in section 9 to pass, with the milestone's new features in its scenes.

The plan ends at M6. Everything after that is in [section 8](#8-later-work-outside-this-plan) and gets its own plan once the engine systems it needs exist.

#### M0: Foundations
- `Runtime/Physics` module skeleton, `Module.lua`, the precompiled header, module registration. `Engine` depends on it.
- `Tests/Physics/Physics-Tests` target.
- `FPhysicsTransform`, `FMassProperties`, `FPhysicsBodyID`, `FBodyStorage`.
- `FPhysicsScene` with body create and destroy, gravity, semi-implicit integration, and damping. No collisions yet.
- `FWorldPhysics` with the fixed-step accumulator, SyncIn and SyncOut, interpolation, and Play/Pause/Stop. `FRigidBodyComponent`. The `OnRegister` and `OnUnregister` hooks.
- `FActorTransform::SetTranslationRotation` and the Euler convention test.
- Determinism foundation: measure the CPU cost of precise floating point, then switch the engine default and add `-ffp-contract=off`. `DeterministicMath` and the exact vector helpers, the `FScopedPhysicsFPState` guard, `GetStepIndex`, `ComputeStateHash`, the fixed-step event, and the golden-hash test harness running on Windows and macOS.
- **Exit:** objects with a rigid body fall in the Sandbox, and Stop restores them. Unit tests run. The falling-bodies scene gives the same state hash on Windows and macOS.

#### M1: Primitive collisions and a correct solver
- Sphere, capsule and box shapes, plus their collider components.
- Broad phase: **brute force** at first, as a correctness reference.
- Narrow phase: all primitive pairs (analytic, and SAT with clipping for boxes), manifolds with feature IDs, the contact cache.
- Soft-step solver: soft contacts, friction, restitution pass, warm starting, relax.
- The debug line list in the renderer, physics debug draw, and `TRACE_SCOPE`s.
- Sandbox projectiles become rigid bodies.
- **Exit:** the box stack, pyramid, restitution and friction scenario tests pass, and you can shoot spheres into a box pyramid.

#### M2: Many objects
- Dynamic AABB tree broad phase (static and moving trees, fat AABBs, the moved buffer).
- Persistent islands and sleeping.
- Speculative contacts.
- The per-step `FMemoryStack` and the SoA hot data.
- The `Physics.Test.*` commands and benchmarks.
- **Exit:** the sleep scenario passes. Target: **2,000 active boxes** settling into a pile at under 5 ms per step on a single thread.

#### M3: Convex hulls and triangle meshes
- `ConvexHullBuilder` (QuickHull) and `FConvexHullShape`, with SAT plus clipping for hull pairs and GJK/EPA with a convex radius.
- `FCompoundShape`.
- `TriangleMeshBuilder` and `FTriangleMeshShape` (SAH BVH, active edges), and convex vs mesh collision.
- The `FMeshCollisionSource` on `FMesh`, lazily cooked shapes cached per mesh, and `FMeshColliderComponent` with `ETriangleMeshUsage`. Until M3b, dynamic mesh colliders use a single convex hull.
- QuickHull gets extra robustness work here (degenerate and nearly coplanar inputs), because the decomposer in M3b calls it thousands of times on voxel corner points.
- **Exit:** Sponza or the sandbox level is a static triangle mesh. Teapots and imported models drop onto it with convex-hull colliders. No ghost bumps sliding across tessellated floors.

#### M3b: Custom convex decomposition
Built in this order, each step with its own tests ([6.11](#611-custom-convex-decomposition)):
1. Voxelizer, the fill modes and the distance field, with a debug view of the voxel grid.
2. Recursive splitting with axis-aligned planes and component splitting, producing voxel hulls.
3. Mesh-accurate hulls by clipping the source triangles.
4. Merging, simplification, settings and quality presets.
5. Concavity-guided and PCA candidate planes, and the High preset's beam search.
6. Engine integration: an asynchronous task at load time, the in-memory cache on `FMesh`, live shape swapping with `SetBodyShape`, and then the `.dxrmesh` cache chunk.

- **Exit:** the decomposition tests in section 9 pass (one hull for convex inputs, ball in the bowl, ray through the teapot handle, deterministic output) and the performance targets in 6.11 are met. Dynamic mesh colliders default to `ConvexDecomposition`.

#### M4: Multithreading and performance
- Parallel narrow phase and broad-phase pair finding, and parallel integration.
- Graph coloring and a per-color parallel solver with an overflow set.
- Wide (SIMD) contact solving through `VectorMath`.
- Every parallel stage uses fixed-size chunks merged in chunk order, and the wide solver matches the scalar solver bit for bit.
- **Exit:** the determinism matrix passes with 1, 4 and all threads. Target **10,000+ active bodies** at 60 Hz within the frame budget on 8 or more cores, and benchmarks show near-linear narrow-phase scaling.

#### M5: Gameplay features
- Raycast, shape cast and overlap queries. Triggers, contact events and collision filtering.
- Bullet CCD (TOI).
- A kinematic character controller (capsule sweep and slide, step-up, slope limit) to replace the Sandbox's free camera movement when playing.
- Optional editor picking through raycasts.
- `SaveState` and `RestoreState`, `Physics.Determinism.DumpState`, and a Sandbox replay command that records the inputs of a session by step number and plays them back.
- **Exit:** the projectile tunneling test passes, a playable character walks on mesh geometry, and a recorded Sandbox session replays to the same final state hash on Windows and macOS.

#### M6: Joints
- Generic joint constraints in the same soft-step solver: fixed, ball socket, hinge, slider, swing-twist cone limits, and motors.
- Joint debug drawing, and joints in `SaveState` and the state hash.
- **Exit:** chains, doors, hinged props and a motor-driven hinge work in the Sandbox, and a long chain stays stable.

```mermaid
flowchart TD
    M0[M0 Foundations] --> M1[M1 Primitives + solver]
    M1 --> M2[M2 Many objects]
    M2 --> M3[M3 Hulls + meshes]
    M2 --> M4[M4 Multithreading + SIMD]
    M3 --> M3b[M3b Custom convex decomposition]
    M3 --> M5[M5 Gameplay features]
    M4 --> M6[M6 Joints]
    M5 --> M6
```

M3 and M4 can proceed in parallel once M2 is done, and M3b can proceed in parallel with M4 and M5 once M3 is done.

---

### 11. Risks

| Risk | Impact | Mitigation |
| --- | --- | --- |
| Robust convex hull building is notoriously finicky (coplanar and degenerate inputs) | Crashes or bad hulls from real assets | Follow Gregorius's QuickHull with face merging and epsilon handling. Fuzz-test on random and degenerate clouds plus every engine asset |
| SAT and clipping edge cases cause jitter (box edge-edge, capsule parallel to a face) | Unstable stacks | Feature IDs, a slight preference for face contacts (hysteresis), scenario tests per pair |
| Ghost collisions on triangle meshes | Objects hop on flat floors | Active edges from M3, plus a dedicated sliding test |
| Euler ↔ quaternion mismatch between `FActorTransform` and physics | Bodies rendered rotated wrongly | The convention unit test in M0, before anything depends on it |
| Interpolation lag confuses gameplay | Off-by-one-frame logic bugs | Document it; gameplay reads physics state from `FRigidBodyComponent` |
| One careless line breaks determinism (a C runtime call, an unordered merge, a compiler flag) | Replays and lockstep sessions drift apart | The rules in 6.12, checked in code review; the golden-hash matrix on Windows and macOS from M0; hash logging to find the first step that differs |
| Precise floating point slows down the rest of the engine | Lower frame rate | Measured in M0 before the default changes; hot spots are optimized in their own code rather than by turning fast math back on |
| A compiler update changes code generation | Golden hashes change | Rare with precise floating point; the matrix catches it; regenerate the goldens and bump `PHYSICS_DETERMINISM_VERSION` |
| Graph-coloring parallelism hurts determinism | Non-reproducible bugs | Colors assigned in constraint-ID order, fixed-size chunks, the multithreaded cells of the determinism matrix |
| Our own convex decomposition is a research-sized project | M3b takes longer than planned, or the quality lags behind CoACD | Ship M3 with single hulls so nothing waits on it; build M3b in testable steps; measurable quality tests (coverage, tightness, ball in bowl); presets to trade time for quality |
| Decomposition is slow on large meshes | Long load times | Always asynchronous, single-hull fallback while cooking, in-memory then `.dxrmesh` caching, voxel budget setting |
| Thin features smaller than a voxel vanish from the voxel grid | Missing collision on thin parts | Surface voxels always count as solid; mesh-accurate hulls restore the real surface; the voxel budget scales with the mesh |
| Scope creep toward the later features before rigid bodies are solid | Nothing ships | Section 8 stays out of the plan until M0–M6 are done and the engine systems it needs exist |
| Float precision far from the origin | Jitter in large worlds | Out of scope for v1. Origin rebasing or double-precision positions later |

---

### 12. Decisions and Open Questions

#### Decided

| Topic | Decision | Where it shows up |
| --- | --- | --- |
| Gravity | `(0, −9.81, 0)` by default. Games such as the Sandbox may change the world gravity or use per-body gravity scale | D4, `FPhysicsScene::SetGravity`, 7.10 |
| Convex decomposition | **Custom**, with no third-party library: voxel-guided splitting with mesh-accurate hulls | D9, 6.11, milestone M3b |
| Component style | **Unity-style**: collider components plus an optional `FRigidBodyComponent`; colliders alone make a static body | D14, 7.2 |
| Determinism | **Cross-platform**: bit-identical results on Windows and macOS, x64 and ARM64, with any thread count | D15, 6.12, every milestone's exit |
| Scope | The plan covers rigid bodies and joints (M0–M6). Anything that needs another engine system first, such as animation, GPU simulation, water or terrain, is later work | Section 8 |

The whole library is written from scratch. Box2D, Jolt, PhysX, V-HACD and CoACD are references to learn from, not dependencies.

#### Still open

The proposed answer is listed first.

1. **Engine-wide precise floating point:** determinism needs it for every module, not just physics (6.12, rule 1). It's a build-setting change, but it touches how every module is compiled. Proposed: measure the cost in M0, and switch if it's small.
2. **Should physics run in Editing mode?** The proposal is that bodies exist but don't step. A "simulate in editor" toggle could come later.
