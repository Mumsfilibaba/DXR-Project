## Physics Primer: How a Game Physics Engine Works

This is the research half of the physics planning work. It is written for someone who knows C++ and rendering but has never written a physics engine. It explains the ideas behind a modern rigid-body engine, the trade-offs between the common techniques, and what we learned from the engines that do this well. The plan for how we build our own lives in [02-PhysicsEngineDesign.md](02-PhysicsEngineDesign.md).

Read it top to bottom the first time. Each section builds on the one before it. The [Glossary](#glossary) at the end is there for when a word stops making sense.

### Contents
- [1. The Big Picture](#1-the-big-picture)
- [2. The Vocabulary: Bodies, Shapes and Materials](#2-the-vocabulary-bodies-shapes-and-materials)
- [3. Making Things Move: Integration and Time Steps](#3-making-things-move-integration-and-time-steps)
- [4. Finding Collisions, Part 1: The Broad Phase](#4-finding-collisions-part-1-the-broad-phase)
- [5. Finding Collisions, Part 2: The Narrow Phase](#5-finding-collisions-part-2-the-narrow-phase)
- [6. Triangle Meshes: The Hard Case](#6-triangle-meshes-the-hard-case)
- [7. Responding to Collisions: Constraints and the Solver](#7-responding-to-collisions-constraints-and-the-solver)
- [8. Impulses or Positions? Two Schools of Solvers](#8-impulses-or-positions-two-schools-of-solvers)
- [9. Fast Objects: Continuous Collision Detection](#9-fast-objects-continuous-collision-detection)
- [10. Handling Thousands of Objects](#10-handling-thousands-of-objects)
- [11. Asking the World Questions: Queries](#11-asking-the-world-questions-queries)
- [12. Beyond Rigid Bodies: Ragdolls, Cloth, Hair, Water](#12-beyond-rigid-bodies-ragdolls-cloth-hair-water)
- [13. Determinism: Same Inputs, Same Results, Every Machine](#13-determinism-same-inputs-same-results-every-machine)
- [14. What the Best Engines Do](#14-what-the-best-engines-do)
- [15. Further Reading](#15-further-reading)
- [Glossary](#glossary)

---

### 1. The Big Picture

A physics engine is a loop that runs at a fixed rate, for example 60 times per second. Each run is called a **step**, and every step does the same three things:

1. **Move everything a little bit.** Apply gravity and other forces, then nudge every object along its velocity.
2. **Find out what is touching.** After moving, some objects overlap or are about to. Find those pairs and work out *where* and *how deep* they touch.
3. **Fix it.** Change velocities (and sometimes positions) so that touching objects push apart, slide with friction, and bounce the right amount.

That's the whole idea. Everything else in this document is about doing those three things **correctly**, **stably** (stacks don't jitter or explode), and **fast** (thousands of objects at once).

```mermaid
flowchart LR
    A[Apply forces<br/>and gravity] --> B[Broad phase<br/>which pairs might touch?]
    B --> C[Narrow phase<br/>exact contact points]
    C --> D[Solver<br/>fix velocities]
    D --> E[Integrate<br/>move bodies]
    E --> F[Sleep / islands<br/>skip resting objects]
    F --> A
```

The game engine and the physics engine talk to each other at the edges of this loop. Game code says "this box weighs 10 kg and starts here", and after each step the physics engine says "the box is now here, rotated like this", which the renderer draws.

**A useful mental model:** the physics world is a *separate, simplified copy* of the game world. The renderer sees a detailed teapot with 10,000 triangles. The physics engine may only see a handful of convex blobs that roughly cover the teapot. Keeping the two separate is what makes physics fast.

---

### 2. The Vocabulary: Bodies, Shapes and Materials

Almost every engine (Box2D, Jolt, PhysX, Bullet) splits an object into three pieces of data.

#### The body: *how it moves*

A **rigid body** is something that moves but never bends. It has:

| Property | What it means | Example |
| --- | --- | --- |
| Position | Where its center of mass is | `(0, 5, 0)` |
| Rotation | Which way it faces, stored as a **quaternion** | identity |
| Linear velocity | How fast it moves, in meters per second | `(0, -3, 0)` |
| Angular velocity | How fast it spins, axis times radians per second | `(0, 1, 0)` |
| Mass | How hard it is to push | `10 kg` |
| Inertia tensor | How hard it is to *spin*, around each axis (a 3×3 matrix) | |
| Damping | Fake air resistance, so things eventually stop | `0.05` |

There are three **motion types**:

- **Static**: never moves. Floors, walls, buildings. Infinite mass. Very cheap, because the engine never has to update them.
- **Dynamic**: fully simulated. Pushed by gravity, forces and collisions.
- **Kinematic**: moved by game code (like an elevator or a moving platform). Other objects collide with it, but it is never pushed back. To the solver it behaves like infinite mass with a velocity.

> **Why do we store the inverse mass?** The solver constantly divides by mass. Engines store `1 / mass` instead, and a static or kinematic body simply has an inverse mass of `0`. "Infinitely heavy" then falls out of the math for free, with no special cases.

#### The shape (collider): *what it looks like to physics*

A **shape** (also called a **collider**) is the geometry used for collision. The common ones, from cheapest to most expensive:

| Shape | Description | Good for |
| --- | --- | --- |
| Sphere | Center and radius | Balls, projectiles, rough stand-ins |
| Capsule | A line segment with a radius ("pill") | Characters, limbs, bottles |
| Box | Half-extents along three axes | Crates, walls, most props |
| Convex hull | The "shrink-wrap" around a set of points | Rocks, irregular props |
| Compound | Several shapes glued into one body | Chairs, tables, anything concave |
| Triangle mesh | Arbitrary triangles | Static level geometry |
| Height field | A grid of heights | Terrain |

**Convex** is the most important word in collision detection. A shape is convex if a straight line between any two points inside it stays inside it. Spheres, boxes and capsules are convex. A torus, a cup or an "L" shape is not. Convex shapes are dramatically easier and faster to collide, because two convex shapes can only touch in one "region", and there is always a single direction that pushes them apart. Most of the cleverness in physics engines is about turning non-convex things into convex things.

One shape can be shared by many bodies. A thousand identical crates all point to the same box shape, and a thousand copies of the same rock share one convex hull. This saves a lot of memory.

#### The material: *how it feels*

- **Friction** (often written μ, "mu"): how much surfaces resist sliding. Ice is about 0.05, rubber on concrete about 1.0.
- **Restitution** (often written e): how bouncy a collision is. `0` means the object does not bounce at all (clay), `1` means a perfectly elastic bounce (a superball).
- **Density**: used to compute mass from the volume of the shape, so artists can say "this is wood" instead of typing in a mass.

When two materials touch, they are combined, commonly friction as `sqrt(μA * μB)` and restitution as `max(eA, eB)`.

#### Mass properties from shapes

Given a shape and a density, the engine computes three things automatically: **mass** (`density × volume`), the **center of mass**, and the **inertia tensor**. For simple shapes there are textbook formulas. A solid sphere of mass *m* and radius *r* has inertia `2/5 · m · r²` around every axis. For a solid box with sides *w, h, d* it's `m/12 · (h² + d²)` around the x-axis, and the same pattern for the others. For convex hulls and meshes, the volume is split into tetrahedra and their contributions are summed.

---

### 3. Making Things Move: Integration and Time Steps

**Integration** means "given velocity and forces, where is the object after a small amount of time *dt*?"

#### Semi-implicit Euler: the standard choice

The simplest correct-enough method, used by nearly every game physics engine, updates velocity first and then position using the *new* velocity:

```cpp
// Linear motion
Velocity += (Gravity + Force * InverseMass) * DeltaTime;
Position += Velocity * DeltaTime;

// Angular motion: spin the quaternion by the angular velocity
AngularVelocity += InverseInertiaWorld * Torque * DeltaTime;
Rotation        += Quaternion(AngularVelocity, 0.0f) * Rotation * (0.5f * DeltaTime);
Rotation.Normalize();
```

Updating position first and velocity second (plain "explicit Euler") looks almost identical but slowly *gains* energy, so orbits spiral outward and springs explode. The order matters. Semi-implicit (also called symplectic) Euler is stable, cheap, and good enough for games.

#### Fixed time steps

Frame times vary: 16 ms, then 21 ms, then 14 ms. If you feed those directly into physics, the simulation behaves differently on fast and slow machines, and occasional long frames make objects tunnel through walls. The universal fix (see Glenn Fiedler's classic article *Fix Your Timestep!*) is to **always step physics with the same `dt`** and run as many steps as are needed to catch up:

```cpp
Accumulator += FrameDeltaTime;

int32 NumSteps = 0;
while (Accumulator >= FixedDeltaTime && NumSteps < MaxStepsPerFrame)
{
    PhysicsScene.Step(FixedDeltaTime);
    Accumulator -= FixedDeltaTime;
    NumSteps++;
}

// How far we are between the last physics state and the next one, from 0 to 1
const float Alpha = Accumulator / FixedDeltaTime;
RenderTransform = Interpolate(PreviousTransform, CurrentTransform, Alpha);
```

Two details make this work:

- **Interpolation.** The screen usually lands between two physics steps. Blending the previous and current physics transforms by `Alpha` gives smooth motion even when the render rate and the physics rate differ.
- **`MaxStepsPerFrame`.** If one step takes longer to compute than the time it simulates, the accumulator grows forever and the game freezes. This is called the "spiral of death". Capping the number of steps per frame means that on overload the game slows down instead of locking up.

A fixed step also makes the simulation **deterministic**: same inputs, same results, which matters for debugging, replays and networking.

---

### 4. Finding Collisions, Part 1: The Broad Phase

With *n* objects there are *n × (n − 1) / 2* possible pairs. For 10,000 objects that is almost **50 million** pairs per step. Testing them all exactly is impossible. The **broad phase** is a cheap, conservative filter that quickly throws away pairs that are definitely *not* touching, so only a small list of "maybe" pairs goes on to the expensive exact test.

The trick is to wrap every shape in an **AABB** (axis-aligned bounding box): the smallest box, aligned to the world axes, that contains the shape. Two AABBs overlap only if their ranges overlap on all three axes, which costs six comparisons. The engine already has this type as `FAABB` in `Core/Math/AABB.h`.

There are four classic broad-phase structures:

| Technique | How it works | Strengths | Weaknesses |
| --- | --- | --- | --- |
| **Brute force** | Test every AABB against every other | Trivial, a good correctness baseline | O(n²), useless past a few hundred objects |
| **Uniform grid / spatial hash** | Put each AABB into the grid cells it covers, then only test objects that share a cell | Very fast when objects are similar in size, easy to parallelize | Bad with mixed sizes: one huge object covers thousands of cells |
| **Sweep and prune** (sort and sweep) | Sort AABB start and end points along an axis, then only test objects whose ranges overlap | Excellent when objects move a little each frame | Degrades when many objects line up on the sort axis; awkward for queries |
| **Dynamic AABB tree** (a bounding volume hierarchy, BVH) | A binary tree where each node's box contains its children's boxes | Handles any sizes, fast raycasts and queries, cheap incremental updates | Pointer-chasing; the tree can slowly degrade without rebalancing |

**What the modern engines use.** Box2D (v2 and v3) uses a **dynamic AABB tree**. Jolt uses a 4-wide tree (a quad tree in its terminology) per "broad-phase layer", rebuilt in the background. Bullet offers both a dynamic tree and sweep and prune. The dynamic tree is the best general-purpose choice, and it doubles as the acceleration structure for raycasts.

Three tricks make a dynamic tree fast in practice:

1. **Fat AABBs.** Each object is inserted with a slightly enlarged box, with a small margin plus some room in the direction it is moving. As long as the object stays inside its fat box, *the tree does not need to change at all*. Most frames, most objects don't touch the tree.
2. **Separate static and dynamic trees.** Static objects never move, so their tree is built once with high quality. Only the (usually smaller) dynamic tree changes. Static objects never need to be tested against other static objects.
3. **Only query what moved.** Pairs between two objects that both stayed inside their fat boxes are already known from last frame. Only objects that left their fat box need to look for new pairs.

```
            [ root AABB ]
            /            \
     [ AABB L ]        [ AABB R ]
     /       \          /       \
  crate1   crate2    sphere1   rock7

Query "what overlaps sphere1's box?": descend only into nodes whose
box overlaps, so most of the tree is skipped in a few comparisons.
```

---

### 5. Finding Collisions, Part 2: The Narrow Phase

For every "maybe" pair, the **narrow phase** answers precisely:

- **Are they touching?**
- **The contact normal**: which direction pushes them apart.
- **The penetration depth**: how far they overlap.
- **Contact points**: where they touch. A box resting flat on the floor needs about four points, not one, or it wobbles.

The result is called a **contact manifold**: one normal and one to four contact points with depths.

#### Specialized functions for simple pairs

For simple shapes you write a dedicated function per pair. **Sphere vs sphere**: they touch if the distance between the centers is less than the sum of the radii. The normal is the direction between the centers. A **capsule** is "all points within radius *r* of a segment", so capsule vs sphere becomes "closest point on a segment to a point" followed by the sphere test, and capsule vs capsule becomes "closest points between two segments". These are fast and exact.

The engine looks up the right function in a table indexed by the two shape types (a **collision dispatch table**). That's faster and simpler than virtual double dispatch.

#### The separating axis test (SAT): for boxes and convex polyhedra

**The idea:** two convex shapes do *not* overlap if and only if there is some direction (an **axis**) where their shadows (projections) don't overlap. Think of shining a flashlight from the side: if you can find any angle where the two shadows have a gap between them, the objects don't touch.

For two convex polyhedra you only need to check a finite set of axes: each face normal of A, each face normal of B, and the cross product of every edge of A with every edge of B. For two boxes, that's 3 + 3 + 9 = 15 axes. The axis with the *smallest overlap* is the contact normal, and its overlap is the penetration depth. Dirk Gregorius's GDC 2013 talk *The Separating Axis Test between Convex Polyhedra* is the standard reference, including the optimizations that make the edge-edge checks cheap.

Once you know the best axis, you generate contact points by **clipping**: take the face of one box that points along the normal, and cut it against the side planes of the other box's face (Sutherland–Hodgman polygon clipping). The points that survive and are below the reference face are the contacts. This is how you get four solid contact points for a box lying flat.

#### GJK and EPA: for any convex shape

SAT needs the faces and edges of both shapes. **GJK** (Gilbert–Johnson–Keerthi) works for *any* convex shape, as long as you can answer one question:

> **Support function:** "What is the point of this shape that is farthest in direction **d**?"

That question is trivial for every convex shape. For a sphere it is `Center + Radius * Normalize(d)`. For a box you pick the corner whose signs match **d**. For a convex hull you take the vertex with the largest dot product with **d**. For a capsule it's the farther segment endpoint plus a radius along **d**. GJK uses these answers to iteratively search for the closest points between two shapes, without ever looking at their faces.

- **GJK** tells you whether the shapes overlap and, if they don't, the closest distance and points. It is fast and converges in a handful of iterations.
- **EPA** (expanding polytope algorithm) runs after GJK finds an overlap and computes the penetration depth and normal.

Many engines collide shapes with a small **convex radius** (rounded corners): a box is treated as a slightly smaller box plus a radius. GJK then works on the shrunken "core" shapes, which usually don't overlap, so the expensive EPA is rarely needed. Jolt and Bullet both use this.

#### Contact persistence and warm starting

Objects resting on each other produce *almost the same* contacts every step. Engines keep the manifold from the previous step and match new contact points to old ones using **feature IDs** (for example "edge 3 of box A against face 1 of box B"). Matched points inherit last step's computed impulse as a starting guess for the solver. This is called **warm starting**, and it is the single biggest reason modern stacks are stable. See section 7.

---

### 6. Triangle Meshes: The Hard Case

The engine's assets are triangle meshes (`FMesh`, `FMeshData`), so this needs special attention. There are two very different situations.

#### Case 1: static triangle meshes (level geometry), which works well

A static level mesh (floors, walls, Sponza) can be a **triangle mesh collider** directly. The recipe:

1. Build a **BVH over the triangles** once, at load time or offline. This is a "mid phase": the broad phase says "this crate's AABB overlaps the level", then the mesh BVH narrows it down to the 5–20 triangles near the crate.
2. Collide the dynamic convex shape against each nearby triangle. A triangle is itself convex, so SAT or GJK works.
3. Merge the per-triangle contacts into a manifold.

There is one notorious bug to handle: **ghost collisions** (also called internal edge collisions). A box sliding across two flat triangles can catch on the shared edge *between* them, because from that one triangle's point of view the edge looks like a real edge sticking up. The box hops or stops for no visible reason. The standard fix is to precompute, for each triangle edge, whether it is **active** (a real convex edge) or **inactive** (a flat or concave seam). Contact normals that point along an inactive edge are then corrected to the face normal. Jolt does this with "active edges", and Box2D has the same concept for chains of segments in 2D.

#### Case 2: moving (dynamic) triangle meshes, which is genuinely hard

Making an *arbitrary* triangle mesh dynamic, like a moving teapot that must collide accurately, is one of the hardest problems in the field:

- A triangle mesh is a **hollow surface with no volume**. Once two surfaces pass through each other, there is no "inside" to measure a penetration depth or a push-out direction. Objects get stuck interlocked.
- Mesh vs mesh means testing many triangle pairs, which is very expensive.
- Thin triangles produce noisy, flipping normals, and the stacks jitter.

That's why the major engines restrict this. Jolt's mesh shapes are meant for static and kinematic bodies and it does not support mesh-vs-mesh collision. PhysX 5 only allows dynamic triangle meshes when they carry a signed distance field, and only on its GPU pipeline. The established ways to get accurate collision for moving complex objects, from cheapest to most accurate:

| Approach | Idea | Accuracy | Cost | Notes |
| --- | --- | --- | --- | --- |
| **Primitive fit** | Fit a box, sphere or capsule to the mesh | Low | Lowest | Often good enough for props |
| **Convex hull** | Shrink-wrap the mesh vertices (QuickHull) | Medium: fills in concavities | Low | Great for rocks; a cup becomes a solid cylinder |
| **Convex decomposition** | Split the mesh into several convex hulls, as a compound shape | High: keeps concavities | Medium; done offline | **The industry-standard answer.** Known algorithms: V-HACD, CoACD (SIGGRAPH 2022); we write our own |
| **Signed distance field (SDF)** | A 3D grid storing the distance to the surface; test the other mesh's points against it | Very high | High memory | PhysX 5 does this on the GPU |
| **Raw triangles vs raw triangles** | Test triangles directly | High until interpenetration | Very high | Unstable; avoid for dynamic bodies |

**The takeaway for us:** "handle arbitrary triangle meshes accurately" should mean
- **static and kinematic** meshes collide using their **exact triangles** (a BVH plus active edges), and
- **dynamic** meshes use **automatic convex decomposition** (several convex hulls computed offline and cached), with a single convex hull or primitive as a cheaper option.

That gives accuracy close to the real triangles while keeping the simulation stable and fast. An SDF path can come later if we need it.

#### How convex decomposition works

We are writing our own decomposition (see the design document), so it's worth understanding the idea.

A *perfect* convex decomposition, where every piece is exactly convex and together they rebuild the mesh exactly, usually needs hundreds or thousands of tiny pieces. That's useless for physics. **Approximate** convex decomposition (Lien & Amato) accepts pieces that are *almost* convex, up to a tolerance, in exchange for a handful of pieces. Ten hulls that are each within 1 cm of the real surface collide almost exactly like the real mesh.

Every practical algorithm is a variation of the same loop:

```
1. Compute the convex hull of the current piece.
2. Measure how much the hull "lies" about the piece: its concavity.
3. If the hull is honest enough, keep it. Done with this piece.
4. Otherwise, cut the piece in two with a plane, chosen where the hull lies the most.
5. Repeat for both halves.
6. Afterwards, merge neighboring pieces back together where the merged hull is still honest
   (cutting is greedy and usually cuts more than it needs to).
```

Picture a coffee mug. Its hull is a solid cylinder that fills the hollow and the gap inside the handle, so it lies a lot. Cut off the handle and it lies less. Split the handle into a few curved segments, and slice the cup wall into a ring of pieces around the hollow, and each piece's hull hugs the real surface closely. A marble dropped into this decomposed mug now falls into the cup instead of bouncing off an invisible lid.

The design choices that separate algorithms:

- **How the shape is represented while cutting.**
  - *Voxels* (V-HACD): turn the mesh into a 3D grid of little cubes, and fill the inside. Cutting is trivial (just sort the cubes by which side of the plane they're on) and it works even when the mesh has holes or overlapping parts, which real game assets often do. The downside is that hulls built from voxels are slightly blocky.
  - *The mesh itself* (CoACD): cut the actual triangles. This is more accurate, but it needs a clean, closed ("watertight") mesh and robust mesh cutting code.
- **How "lying" is measured.**
  - *Volume*: how much empty space the hull adds. This is simple, but a thin slot that matters a lot for collision (a gap a coin should slide into) barely changes the volume.
  - *Distance*: how far the hull's surface reaches away from the real shape (a Hausdorff distance). This is what actually decides whether another object collides with "nothing". CoACD calls this *collision-aware* concavity.
- **How the cutting plane is chosen.** Try many axis-aligned planes and score them; cut through the deepest concavity; or search a few cuts ahead (CoACD uses a tree search) for better results at a higher cost.

Decomposition is slow (milliseconds for simple props, seconds for complex models), so it's always done once, when a mesh is imported or loaded, and the result is cached. It never runs every frame.

---

### 7. Responding to Collisions: Constraints and the Solver

Now we know *what* is touching. The **solver** decides how velocities change so objects stop overlapping, slide with friction and bounce correctly.

#### Constraints

A **constraint** is a rule that limits how bodies can move. Physics engines express almost everything as constraints:

- **Contact (non-penetration):** "At this point, A and B may not move further into each other." This is a *one-sided* rule: it can push, but never pull. Things are allowed to separate.
- **Friction:** "At this point, resist sliding sideways, but only up to μ times the push force." This is called the **Coulomb friction model**.
- **Joints** (later, for ragdolls): "These two points stay together" (ball socket), "only rotate around this axis" (hinge), and so on.

#### Impulses

An **impulse** is an instant change in momentum, a "kick". Instead of applying forces over time, collision solvers compute the exact impulse that fixes each contact. Applying an impulse `J` along a normal `n` at a point that is offset `r` from the center of mass:

```cpp
LinearVelocity  += J * Normal * InverseMass;
AngularVelocity += InverseInertiaWorld * CrossProduct(Offset, J * Normal);
```

The impulse that stops two bodies from approaching along the normal is:

```
            -(1 + e) · (relative velocity · n)
J  =  ─────────────────────────────────────────────────────────────────────────
      1/mA + 1/mB + (rA × n)ᵀ · IA⁻¹ · (rA × n) + (rB × n)ᵀ · IB⁻¹ · (rB × n)
```

Don't be scared by it:
- The **top** says "how fast are they moving into each other", times `(1 + e)` for bounciness.
- The **bottom** is the **effective mass**: how hard the contact point is to move, combining both bodies' mass *and* their resistance to rotation at that point. Hitting a door near its hinge feels heavier than hitting it at the handle. This term is why.

#### Why we need iteration: sequential impulses

With one contact you could solve it exactly. But a stack of ten boxes has around forty contacts, and fixing one changes the velocities that the others see. Solving them all simultaneously means solving a large matrix problem with inequalities (an LCP, a *linear complementarity problem*), which is expensive.

The trick everyone uses was popularized by Erin Catto (author of Box2D) as **sequential impulses**. Mathematically it is called *projected Gauss–Seidel* (PGS):

> Loop over the contacts and fix each one in turn, using the latest velocities. Repeat the whole loop several times. Each pass gets closer to the right answer.

The key detail is **clamping the accumulated impulse**, not the per-iteration impulse:

```cpp
// One contact point, one solver iteration
const float RelativeNormalVelocity = DotProduct(GetRelativeVelocity(Contact), Contact.Normal);

float Lambda = -RelativeNormalVelocity * Contact.EffectiveMass;

// Clamp the running total: a contact may push but never pull
const float OldImpulse = Contact.AccumulatedImpulse;
Contact.AccumulatedImpulse = Math::Max(OldImpulse + Lambda, 0.0f);
Lambda = Contact.AccumulatedImpulse - OldImpulse;

ApplyImpulse(Contact, Lambda * Contact.Normal);
```

Friction works the same way along two tangent directions, with the accumulated friction impulse clamped to `[-μ · NormalImpulse, +μ · NormalImpulse]`.

And here is why **warm starting** matters so much: a resting stack needs almost the same impulses every step. If each step starts from last step's accumulated impulses instead of from zero, the solver is already nearly converged, and a handful of iterations is enough.

#### Fixing overlap: position drift

Velocities alone can't undo overlap that already happened (from big time steps, or from numeric error building up). Engines need a way to push overlapping objects apart. Four approaches, oldest to newest:

| Method | Idea | Problem |
| --- | --- | --- |
| **Baumgarte stabilization** | Add a bit of "push-out velocity" proportional to penetration | Adds energy: objects pop out and bounce, stacks jitter |
| **Split impulses** | Compute the push-out in a separate velocity that is thrown away after moving | Better, but more code and tuning |
| **Non-linear Gauss–Seidel (NGS)** | Iterate directly on positions after the velocity solve | Used by Box2D v2 and Jolt ("position steps"); costs extra iterations |
| **Soft constraints** | Treat the contact as a very stiff, critically damped spring | Stable and physically grounded; the basis of Box2D v3 |

**Soft constraints** deserve a closer look because they are where modern engines have converged. Instead of a magic "push 20% of the error per step" factor, you describe the constraint like a spring: *how stiff it is*, as a frequency in **hertz**, and *how damped it is*, as a **damping ratio**. The math (Erin Catto, GDC 2011, *Soft Constraints*) turns those two numbers into a bias and an impulse scale that remain stable for any time step. One set of parameters works for every mass and every frame rate.

#### Substepping: the modern breakthrough

Both research and practice since about 2019 agree on something surprising: **taking several small steps beats taking one big step with many solver iterations**, for the same amount of computation. The paper *Small Steps in Physics Simulation* (Macklin et al., 2019) showed this for position-based solvers. Erin Catto's 2024 *Solver2D* experiment compared eight solvers side by side on hard test scenes (tall stacks, large mass ratios, long chains). The winner, a substepped solver with soft constraints that he called *TGS Soft*, became **Box2D v3's "Soft Step" solver**.

The structure of a soft-step physics step is:

```
Collide once: broad phase + narrow phase, then build contact constraints
For each substep (for example 4):
    Integrate velocities  (gravity, forces)
    Warm start            (apply last impulses)
    Solve                 (soft constraints, with position correction)
    Integrate positions
    Relax                 (solve again without position correction, removes the extra bounce it added)
Apply restitution         (bounces, done once at the end)
Store impulses            (for next step's warm start)
```

An important performance detail: **collision detection runs only once per step**, not once per substep. Within the substeps the solver estimates how the penetration changes from how much the bodies moved, which is cheap. The expensive work happens once, and the cheap work is repeated.

#### Restitution, done separately

Bounciness is applied in its own pass at the end, using the velocity the bodies had when they first hit. Mixing it into the main solve makes resting objects jitter, because tiny resting velocities would get "bounced" every step.

---

### 8. Impulses or Positions? Two Schools of Solvers

There are two families of solvers, and this matters for our long-term goals (cloth, hair, water).

**Velocity-based (impulse) solvers** compute velocity changes, as in section 7. Used by Box2D, Jolt, PhysX, Bullet and Bepu.
- ✅ The best results for rigid bodies: stable stacks, correct friction, high mass ratios, joints.
- ✅ Decades of production use.
- ❌ Awkward for stretchy and soft things.

**Position-based dynamics (PBD / XPBD)** directly moves *particles* to satisfy constraints, then derives velocity from how far they moved. Introduced by Müller et al. (2007). **XPBD** (Macklin, Müller, Chentanez, 2016) added proper stiffness ("compliance"), so results no longer depend on the iteration count.
- ✅ Extremely robust and simple. It cannot explode, because it only ever moves points to valid places.
- ✅ **The standard for cloth, ropes, hair, soft bodies and particle fluids.** One framework covers all of them, which is the idea behind NVIDIA FleX (*Unified Particle Physics*, Macklin et al., 2014).
- ✅ Can do rigid bodies too (*Detailed Rigid Body Simulation with XPBD*, Müller et al., 2020).
- ❌ For rigid stacks and friction, impulse solvers still tend to be more robust. XPBD was one of the solvers in Catto's 2024 comparison, and the impulse-based soft-step solver came out ahead overall for rigid bodies.

**Practical conclusion:** use the **impulse-based, substepped soft-step solver for rigid bodies** (and ragdolls, which are rigid bodies plus joints). Add an **XPBD particle solver later for cloth, hair, ropes, soft bodies and water**, running in the same physics step and colliding against the same rigid colliders. This is how commercial engines are structured: rigid bodies and "deformables" use different solvers but share collision geometry.

---

### 9. Fast Objects: Continuous Collision Detection

A bullet moving at 300 m/s covers 5 m per step at 60 Hz. One step it is in front of a 10 cm wall, the next step it is behind it, and the two never "touched". This is called **tunneling**. Fixes, cheapest first:

1. **Smaller time steps.** Substepping helps a bit, but doesn't solve bullets.
2. **Speculative contacts.** Create contacts for pairs that are *close* (within the distance they could travel this step), even if they're not touching yet. The solver then only lets them close the gap, never pass through it. This is cheap and catches most cases. Box2D v3 relies on it heavily.
3. **Time of impact (TOI) sweeps.** For objects flagged as fast ("bullets"), sweep the shape along its path, find the exact moment of first contact, and stop it there. More expensive, so it is used selectively. Box2D calls this a "bullet" flag, and Jolt calls it `MotionQuality::LinearCast`.

The engine's sandbox fires projectile spheres today, so this is directly relevant: the default is speculative contacts, and projectiles get the bullet flag.

---

### 10. Handling Thousands of Objects

This is the part you care about most: "handle a lot of objects". Here are the techniques that make the difference, roughly in order of impact.

#### 1) Sleeping and islands: don't simulate what isn't moving

In most scenes most objects are **at rest**: a pile of 5,000 crates eventually settles. If a body's velocity stays below a small threshold for about half a second, put it to **sleep**: stop integrating it, stop solving its contacts, and stop updating it in the broad phase. It costs almost nothing until something wakes it.

You can't put one box in a stack to sleep while the others move, or the stack would freeze in mid-air. So bodies are grouped into **islands**: sets of bodies connected through contacts or joints. An island only sleeps when *all* its bodies are calm, and touching any of them wakes the whole island. Static bodies don't join islands (the floor doesn't connect every crate in the level into one island).

With sleeping, "10,000 bodies" in practice often means "300 awake bodies plus 9,700 almost free ones".

#### 2) A good broad phase

Covered in section 4: a dynamic AABB tree with fat AABBs, separate static and dynamic trees, and only re-querying bodies that moved.

#### 3) Data-oriented memory layout

The solver touches the same few fields (velocity, inverse mass, inverse inertia) of every body many times per step. Storing them in tight arrays (**structure of arrays**, SoA) instead of scattered across objects keeps the CPU cache full of useful data. Bodies are addressed by **handles** (an index plus a generation counter), not pointers, so storage can be packed and reused safely. All temporary per-step data (contact constraints, island lists) comes from a **stack allocator** that is reset each step, with no `new` or `delete` in the hot loop. The engine already has `FMemoryStack` in `Core/Memory`.

#### 4) Multithreading

Different stages parallelize differently:

| Stage | How easy to parallelize | How |
| --- | --- | --- |
| Integrate bodies | Trivial | Split the body array across workers |
| Broad phase update | Moderate | Update moved proxies, then query pairs in parallel |
| **Narrow phase** | **Easy and the biggest win** | Every pair is independent: `ParallelFor` over pairs, with per-thread output buffers |
| **Solver** | Hard | Two contacts that share a body can't be solved at the same time |

For the solver there are two strategies. **Islands**: different islands share no bodies, so solve them on different threads. Simple, but one giant pile becomes one giant island on one thread. **Graph coloring**, used by Box2D v3: give every constraint a "color" so that no two constraints of the same color share a dynamic body, then solve all constraints of one color in parallel. Static bodies don't count, because they never move. This parallelizes even one giant pile. In Box2D v3 islands are only used for sleeping, and graph coloring handles the parallel solve.

The engine already has a task graph with `Tasks::Launch` and `Tasks::ParallelFor` in `Core/Tasks`, which is exactly what this needs.

#### 5) SIMD ("wide") solving

Once constraints of the same color are independent, you can solve 4 (SSE, NEON) or 8 (AVX2) of them *in one instruction* using SIMD vectors. Box2D v3 does this, and Bepu Physics is built entirely around it. It comes later, once everything else works. The engine's `Core/Math/VectorMath` layer already abstracts SSE and NEON.

#### What it all buys

Modern CPU engines (Box2D v3, Jolt, Bepu) simulate **tens of thousands** of active rigid bodies in real time on a desktop CPU by combining all of the above. We'll reach that incrementally. The design doc sets concrete milestones.

---

### 11. Asking the World Questions: Queries

Gameplay constantly asks the physics world questions, and they reuse the broad-phase tree and the narrow-phase routines:

- **Raycast:** "What does this ray hit first?" Used for shooting, line of sight, and mouse picking in the editor.
- **Shape cast (sweep):** "If I move this capsule along this path, what does it hit first?" The basis of character controllers.
- **Overlap:** "What is inside this sphere right now?" Explosions, trigger volumes.
- **Triggers:** shapes that report "something entered or left" but don't physically block anything.
- **Contact events:** "these two started or stopped touching, this hard". Used for sounds, damage and particles. They are collected during the step and delivered on the main thread afterwards, never from worker threads in the middle of a step.
- **Collision filtering:** "players don't collide with their own projectiles". Usually done with **category and mask bit-fields**: two shapes collide only if each one's category is in the other's mask.

---

### 12. Beyond Rigid Bodies: Ragdolls, Cloth, Hair, Water

We aren't building these now, but the architecture must not block them. Here is what each one needs.

| Simulation | How it is usually done | Solver family | Where it runs | What the engine needs first |
| --- | --- | --- | --- | --- |
| **Ragdoll** | Rigid bodies (capsules per bone) plus **joints** (ball socket with cone limits, hinges) and motors to follow animation ("powered ragdoll") | Impulse (the same rigid solver) | CPU | **Skeletal animation and skinned meshes** (the engine doesn't have them yet), joints in the solver |
| **Cloth** | A grid of particles with distance, bending and long-range attachment constraints | XPBD | CPU or GPU compute | Particle solver, collision against capsules, spheres and meshes; dynamic vertex buffers |
| **Hair / fur** | Strands of particles with stretch, bend and twist constraints (*Cosserat rods*, or "follow the leader" for speed). Simulate a few hundred guide hairs and interpolate thousands of render hairs | XPBD or follow the leader | GPU compute | Strand rendering, GPU particle solver, collider export to the GPU |
| **Ropes and chains** | Particles with distance constraints (or rigid links with joints) | XPBD (or impulse) | CPU | Particle solver |
| **Soft bodies** (jelly, tires) | Tetrahedral meshes with volume constraints, or shape matching | XPBD | CPU or GPU | Tet-mesh generation, particle solver |
| **Water, small scale** (splashes, pouring) | **Particle fluids**: SPH, or Position Based Fluids (Macklin & Müller, 2013). Particles push each other to keep density constant | XPBD / SPH | GPU | Neighbor search (spatial hash), fluid surface rendering |
| **Water, large scale** (lakes, oceans) | **Height fields** (shallow-water equations) or FFT ocean waves. Floating objects use **buoyancy**: compute the submerged volume of each collider and push up | Grid / analytic | GPU (waves) plus CPU (buoyancy) | Buoyancy forces on rigid bodies, water height queries |
| **Water, high quality** (offline-like) | Grid plus particle hybrids: FLIP and APIC | Grid solvers | GPU | Large engineering effort; probably out of scope |
| **Destruction** | Pre-fracture meshes (Voronoi) into convex pieces, swapped in on impact | Impulse | CPU | Compound shapes, convex hulls, runtime body creation |
| **Vehicles** | One rigid body plus raycast or shape-cast "wheels" with spring suspension | Impulse plus queries | CPU | Queries, a constraint or force API |

Two architectural lessons fall out of this table:

1. **Collision geometry must be shareable between solvers.** Cloth, hair and particles all collide against the same colliders the rigid bodies use. The shape and query layer should be independent of the rigid-body solver.
2. **The physics step should be a pipeline of "systems"**: a rigid body system first, and later cloth, particle and fluid systems, each one able to read the collision world. GPU-based systems (hair, fluids) need a compact snapshot of colliders uploaded to the GPU each frame.

---

### 13. Determinism: Same Inputs, Same Results, Every Machine

A simulation is **deterministic** if the same starting state and the same inputs always produce *bit-for-bit* the same results. This sounds automatic (computers are exact, aren't they?) but it is one of the hardest properties to get right, and it is very hard to add after the fact.

#### Why it matters

- **Replays.** Record only the player's inputs (a few bytes per frame) instead of every object's position. Play the inputs back and the whole match unfolds identically.
- **Lockstep networking.** Every machine runs the full simulation and the players only send each other their inputs. Real-time strategy games with thousands of units work this way, because sending every unit's position would be far too much data.
- **Rollback networking.** Fighting games and some action games predict ahead, and when a late input arrives they rewind to a saved state and re-simulate. The re-simulation must reproduce exactly what the other machine computed.
- **Reproducible bugs.** A saved state plus an input log reproduces a physics bug on any developer's machine, every time.
- **Testing.** Tests can compare results exactly, instead of with fuzzy tolerances.

Not every networked game needs it. Most shooters use *server-authoritative state replication*: the server simulates, sends positions to the clients, and clients only predict. That works without determinism, though determinism still makes prediction better. Lockstep, rollback and input-only replays require it.

#### Three levels of determinism

1. **Same run:** running a scene twice in the same process gives the same result. This is fairly easy.
2. **Same build, same kind of machine:** the same executable on two identical PCs. This is harder, because thread timing differs between runs.
3. **Cross-platform:** a Windows PC with an AMD or Intel CPU and a Mac with an Apple chip agree to the last bit. This is the hardest, and it's what this engine is aiming for.

#### The butterfly effect: why "almost the same" is useless

Physics is chaotic. A difference in the last bit of one box's position changes which corner touches first, which changes the bounce, which changes the next collision. Within a few seconds a falling pile ends up in a visibly different shape. So two machines can't merely agree *approximately*. They must agree exactly, or they drift apart.

#### Why computers disagree about math

Floating-point numbers have limited precision, so every operation rounds. Rounding makes the **order of operations** matter:

```
float A = 100000000.0f, B = -100000000.0f, C = 1.0f;

(A + B) + C  =  0 + 1            = 1
A + (B + C)  =  A + (-100000000) = 0     // -100000000 + 1 rounds back to -100000000
```

The basic operations (`+ − × ÷` and square root) are defined exactly by the IEEE 754 standard, so every modern CPU computes them identically, *as long as they are done in the same order with the same precision*. Every way that order or those operations can change is a way to break determinism:

| Source of difference | What happens | The fix |
| --- | --- | --- |
| **"Fast math" compiler settings** | The compiler is allowed to reorder, combine and approximate math for speed, and different compilers do it differently | Compile with precise floating point |
| **Fused multiply-add (FMA)** | `a * b + c` may be done as one instruction with one rounding instead of two. Compilers for Apple chips do this by default, while x86 builds often don't | Turn contraction off (`-ffp-contract=off` on Clang) |
| **Library functions** (`sin`, `cos`, `atan2`, `exp`) | Each platform's C library computes them with different algorithms, so they disagree in the last bits | Write our own versions from basic operations |
| **Approximate SIMD instructions** (`rsqrt`, `rcp`) | Fast estimates of `1/sqrt(x)` and `1/x` give different results on Intel, AMD and Apple chips | Use real division and square root |
| **Different summation orders in SIMD code** | A 4-wide dot product may add lanes in a different order than the scalar code | Pick one order and implement it identically everywhere |
| **Multithreading** | Whichever thread finishes first writes its contacts first, so the order changes from run to run | Merge results in a fixed order, never "first come, first served" |
| **Pointers and hash tables** | Memory addresses differ between runs and machines, so sorting or hashing by pointer changes the order | Order everything by stable IDs |
| **Tiny numbers (denormals)** | CPUs can be switched to flush very small numbers to zero, and the platforms flush in subtly different ways | Set one explicit mode on every thread that runs physics |
| **Time-dependent decisions** | "Rebuild the tree when the background thread finishes" depends on timing | Make every decision depend on the step number, never on the clock |

#### How it's done in practice

Box2D v3 lists cross-platform determinism as a feature, and Jolt offers a cross-platform deterministic build option. Both follow the same recipe: precise floating point with no fused multiply-add, their own implementations of trigonometric functions, careful ordering of every parallel step, and tests that compare state hashes across platforms. The cost is small, typically a few percent of speed, because the engine keeps all its algorithms and only gives up a few compiler tricks.

The most important lesson from both: **determinism must be designed in from the first line and tested continuously.** A single careless line, such as one `std::sin`, one unordered merge or one compiler flag, silently breaks it, and finding that line after months of development is extremely painful.

---

### 14. What the Best Engines Do

We are writing our own engine, but we should learn from the best. A short tour:

- **Box2D v3** (Erin Catto, 2024, MIT license). 2D, but the best-documented modern solver design in existence: soft-step substepping, graph coloring, SIMD, persistent islands for sleeping, speculative contacts and a dynamic AABB tree. Catto's blog posts (*Solver2D*, *Simulation Islands*, *Determinism*) and GDC talks are essential reading. Most of our rigid-body solver design maps directly from 2D to 3D.
- **Jolt Physics** (Jorrit Rouwe, MIT license). A production 3D engine, used in *Horizon Forbidden West*. Clean architecture: bodies addressed by `BodyID`, separate object layers and broad-phase layers, a 4-wide tree broad phase, convex radius plus GJK/EPA, active edges for meshes, sequential impulses with velocity and position steps, a job system, optional cross-platform determinism, plus soft bodies, ragdolls, characters and vehicles. Rouwe's GDC 2022 talk *Architecting Jolt Physics for Horizon Forbidden West* is the best overview of how a modern 3D engine is put together.
- **PhysX 5** (NVIDIA, BSD-3). An industry standard (Unreal 4, Unity). Notable for its GPU pipeline, SDF-based dynamic triangle meshes, and particles and deformables on the GPU.
- **Bullet** (Erwin Coumans). Older but approachable, with lots of resources online.
- **Bepu Physics v2** (C#). Built entirely around SIMD-wide data layouts; a great reference for performance.
- **Rapier** (Rust). A modern, readable codebase with a good documentation site.

> **Note on sources:** the descriptions of Box2D v3 and Jolt above come from their public documentation, blog posts and talks as read before this document was written. While writing, the box2d.org and jrouwe.github.io sites were blocked by this environment's network policy and could not be re-read; web search results were used to re-confirm the key claims (Soft Step's origin in Solver2D, PhysX 5's SDF requirement for dynamic meshes, CoACD, and V-HACD v4's fill modes, volume-error stopping rule and shrink-wrap option).

---

### 15. Further Reading

**Start here (beginner-friendly):**
- Matthias Müller, *Ten Minute Physics*. A free video series with tiny, complete JavaScript examples of PBD, cloth, fluids and soft bodies.
- Glenn Fiedler, *Fix Your Timestep!* and *Integration Basics* (gafferongames.com).
- Erin Catto, *Fast and Simple Physics using Sequential Impulses* (GDC 2006) and *Iterative Dynamics with Temporal Coherence* (GDC 2005). See box2d.org/publications.
- Ian Millington, *Game Physics Engine Development* (book).

**Collision detection:**
- Christer Ericson, *Real-Time Collision Detection* (book, 2004). The bible: every intersection test, BVHs and grids.
- Dirk Gregorius, *The Separating Axis Test between Convex Polyhedra* (GDC 2013), *Implementing QuickHull* (GDC 2014), *Robust Contact Creation for Physics Simulations* (GDC 2015).
- Erin Catto, *Computing Distance using GJK* (GDC 2010), *Dynamic Bounding Volume Hierarchies* (GDC 2019).
- Gino van den Bergen, *A Fast and Robust GJK Implementation for Collision Detection of Convex Objects* (1999).
- Lien, Amato, *Approximate Convex Decomposition of Polyhedra* (2007). The concept of approximate decomposition.
- Mamou, Ghorbel, *A Simple and Efficient Approach for 3D Mesh Approximate Convex Decomposition* (HACD, ICIP 2009), and V-HACD (Khaled Mamou; version 4 rewritten by John Ratcliff, 2022).
- Wei et al., *Approximate Convex Decomposition for 3D Meshes with Collision-Aware Concavity and Tree Search* (CoACD, SIGGRAPH 2022).
- Felzenszwalb, Huttenlocher, *Distance Transforms of Sampled Functions* (2012). A fast exact distance field on a grid, which our concavity metric uses.

**Solvers:**
- Erin Catto, *Soft Constraints* (GDC 2011).
- Erin Catto, *Solver2D* (blog post, 2024) and *Releasing Box2D 3.0* (2024).
- Macklin, Müller, Chentanez, *XPBD: Position-Based Simulation of Compliant Constrained Dynamics* (2016).
- Macklin et al., *Small Steps in Physics Simulation* (SCA 2019).
- Müller et al., *Detailed Rigid Body Simulation with Extended Position Based Dynamics* (SCA 2020).
- Jorrit Rouwe, *Architecting Jolt Physics for Horizon Forbidden West* (GDC 2022).

**Determinism:**
- Erin Catto, *Determinism* (Box2D blog, 2024).
- Glenn Fiedler, *Floating Point Determinism* and *Deterministic Lockstep* (gafferongames.com).
- Bruce Dawson, *Floating-Point Determinism* (randomascii blog).
- The Jolt Physics documentation's section on deterministic simulation.

**Deformables and fluids (for later):**
- Müller, Heidelberger, Hennix, Ratcliff, *Position Based Dynamics* (2007).
- Macklin, Müller, *Position Based Fluids* (SIGGRAPH 2013).
- Macklin, Müller, Chentanez, Kim, *Unified Particle Physics for Real-Time Applications* (SIGGRAPH 2014).
- Müller, Kim, Chentanez, *Fast Simulation of Inextensible Hair and Fur* (2012).
- Kugelstadt, Schömer, *Position and Orientation Based Cosserat Rods* (2016).
- Müller, Charypar, Gross, *Particle-Based Fluid Simulation for Interactive Applications* (SPH, 2003).
- NVIDIA PhysX 5 documentation, the *Rigid Body Collision* chapter on SDF triangle meshes.

---

### Glossary

| Term | Meaning |
| --- | --- |
| **AABB** | Axis-aligned bounding box. A box aligned to the world axes that contains a shape. |
| **Angular velocity** | Spin, as a vector: the direction is the spin axis, the length is the speed in radians per second. |
| **Broad phase** | Cheap filter that finds pairs whose AABBs overlap. |
| **BVH** | Bounding volume hierarchy. A tree of boxes used to find things quickly. |
| **CCD** | Continuous collision detection. Prevents fast objects from tunneling. |
| **Collider / shape** | The geometry physics uses for a body. |
| **Compound shape** | Several shapes rigidly attached to one body. |
| **Constraint** | A rule limiting motion (contact, friction, joint). |
| **Contact manifold** | A contact normal plus 1–4 contact points between two shapes. |
| **Convex** | A shape where the line between any two inside points stays inside. |
| **Convex decomposition** | Splitting a concave mesh into several convex pieces. |
| **Convex radius** | Rounding added to a shape's corners so GJK can work on a smaller core. |
| **Damping** | Artificial loss of velocity over time, like air resistance. |
| **Determinism** | Same inputs give bit-identical outputs. |
| **Effective mass** | How hard it is to move a contact point, combining mass and rotational inertia. |
| **EPA** | Expanding polytope algorithm. Finds penetration depth after GJK detects overlap. |
| **Fat AABB** | An enlarged AABB stored in the tree so small movements don't require tree updates. |
| **Feature ID** | Identifier of the vertex, edge or face that produced a contact, used to match contacts across steps. |
| **GJK** | Gilbert–Johnson–Keerthi. Finds the distance between, or overlap of, two convex shapes using support functions. |
| **Ghost collision** | A false bump when sliding over the seam between two triangles. |
| **Graph coloring** | Grouping constraints so no two in a group share a body, which enables parallel solving. |
| **Impulse** | An instant change in momentum (mass × velocity). |
| **Inertia tensor** | A 3×3 matrix describing resistance to rotation about each axis. |
| **Integration** | Advancing position and velocity over a time step. |
| **Island** | A group of bodies connected through contacts or joints; they sleep and wake together. |
| **Kinematic body** | Moved by code, pushes others, never pushed back. |
| **Narrow phase** | The exact collision test producing contact manifolds. |
| **PBD / XPBD** | (Extended) position-based dynamics. Solves constraints by moving particles directly. |
| **PGS / sequential impulses** | Iterative solver that fixes one constraint at a time, repeatedly. |
| **Quaternion** | A 4-number representation of rotation; no gimbal lock, cheap to combine and normalize. |
| **Restitution** | Bounciness, from 0 (none) to 1 (perfect). |
| **SAT** | Separating axis test. Convex shapes don't overlap if some axis separates their projections. |
| **SDF** | Signed distance field. A grid storing the distance to a surface (negative inside). |
| **SIMD** | Single instruction, multiple data. Processing 4–8 values at once. |
| **Sleeping** | Skipping simulation of bodies at rest. |
| **Soft constraint** | A constraint modeled as a stiff damped spring (hertz plus damping ratio) for stability. |
| **Speculative contact** | A contact created *before* objects touch, to prevent tunneling. |
| **Static body** | Never moves; infinite mass. |
| **Substepping** | Splitting one physics step into several smaller solver steps. |
| **Support function** | Returns the farthest point of a shape in a given direction. |
| **Tunneling** | A fast object passing through a thin one between two steps. |
| **Warm starting** | Starting the solver from last step's impulses so it converges faster. |
