## Physics

Planning documents for the engine's custom physics library.

| Document | What it is |
| --- | --- |
| [01-PhysicsPrimer.md](01-PhysicsPrimer.md) | Research written for physics beginners: how a physics engine works, the trade-offs between techniques, how to handle thousands of objects and arbitrary triangle meshes, and what ragdolls, cloth, hair and water need later. |
| [02-PhysicsEngineDesign.md](02-PhysicsEngineDesign.md) | The plan: architecture, key decisions, the `Runtime/Physics` module layout and API, how it integrates with `FWorld`, actors, components and `FMesh`, cross-platform determinism, testing, milestones M0–M6 (including our own convex decomposition, M3b), the later work that is outside the plan, decisions made so far, and open questions. |

Start with the primer if the terms *broad phase*, *contact manifold* or *warm starting* are new. Start with section 1 of the design document for the short version.
