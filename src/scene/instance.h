/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

/* Nested instancing, the host step (USD Nodes ADR 0082, phase E1). An application describes its instances as a
 * tree: an InstanceArray places one child (a prototype object or an InstanceGroup) N times, a group places its
 * objects and arrays as a whole, so a forest is an array of tree groups, each a trunk object and an array of leaves.
 * Every device still renders one Object per final placement: InstanceExpansion makes them in the scene update, before
 * the managers run, so they need no change. The kernel reading the tree itself is the next phase. */

#include "scene/procedural.h"

#include "util/boundbox.h"
#include "util/map.h"
#include "util/param.h"
#include "util/transform.h"
#include "util/types.h"
#include "util/vector.h"

#include <unordered_set>
#include <utility>

CCL_NAMESPACE_BEGIN

class DeviceScene;
class Geometry;
class InstanceGroup;
class Object;

/* Per-element values of an object attribute (an instance primvar): `width` floats (1 to 4) per element. */
struct InstanceAttribute {
  ustring name;
  int width = 1;
  vector<float> values;

  bool operator==(const InstanceAttribute &other) const
  {
    return name == other.name && width == other.width && values == other.values;
  }
};

/* The nested objects that stand at the same placements: the meshes of one scattered asset. They
 * share the placements' tables in the kernel and one acceleration structure, their own (each with
 * its transform) inside one per level: with one per object and level, a ray entered as many
 * structures over the same area as the asset has meshes (USD Nodes ADR 0082, amendment
 * 2026-12-22). */
struct InstanceAsset {
  /* Two or more, in the scene's order. The first stands for all in the top level. */
  vector<Object *> objects;

  bool is_first(const Object *object) const
  {
    return objects.front() == object;
  }
  bool is_traceable() const;
  /* Of its traceable objects: all their placements' bounds, any of their visibility. */
  BoundBox bounds() const;
  uint visibility_for_tracing() const;
};

class InstanceArray {
 public:
  /* What each element places: a prototype (an Object outside scene->objects, whose settings, geometry and shaders
   * every placement copies) or a group. */
  Object *object = nullptr;
  InstanceGroup *group = nullptr;
  /* With an object: its own colour wins over the elements' (the prim has one). */
  bool keep_object_color = false;

  /* Element transforms from the child's space to the array's parent space, per motion step: steps[step][element].
   * One step when the elements do not move. */
  vector<vector<Transform>> steps;
  /* Per-element data, empty when the array does not author it; an inner array's wins over an outer one's. */
  vector<float3> colors;
  vector<InstanceAttribute> attributes;
  /* An application's own per-copy values (Blender's random id, its instancer's generated and UV coordinates): empty
   * when not authored; the innermost level that has them wins. Without, a placement's random id is
   * hash(geometry name, flattened index) and its dupli coordinates the prototype's (USD Nodes plan 32 › A). */
  vector<uint> random_ids;
  vector<float3> dupli_generated;
  vector<float2> dupli_uvs;
  /* On a chain's root array: a random id per placement of the chain's prototype, outer-major (its flattened index),
   * winning over every level's `random_ids` — for an application whose random id of a nested copy depends on every
   * level's id (Blender's). Empty: as above. */
  vector<uint> placement_random_ids;

  size_t size() const
  {
    return steps.empty() ? 0 : steps.front().size();
  }

  /* After changing anything above: the root arrays placing it are expanded again. */
  bool modified = true;
  /* Set by generate() when it was modified, never the same for two states of any array: what a device built from the
   * array is kept while it stays (USD Nodes plan 34 › G). */
  uint64_t revision = 0;
  /* A hash of `steps` (128 bits: taken as equal when it is), set with the revision: which arrays
   * place alike. */
  uint64_t placement_key[2] = {0, 0};

  /* chain_bounds' last result for this revision, around a child with these bounds and (innermost) transform. */
  struct Bounds {
    uint64_t revision = 0;
    BoundBox child = BoundBox::empty;
    Transform object_tfm;
    BoundBox all = BoundBox::empty;
  };
  mutable Bounds bounds;
};

class InstanceGroup {
 public:
  struct Member {
    Object *object;
    bool keep_object_color;
  };
  vector<Member> objects;
  vector<InstanceArray *> arrays;

  bool modified = true;
};

class InstanceExpansion : public Procedural {
 public:
  NODE_DECLARE

  InstanceExpansion();
  ~InstanceExpansion() override;

  /* The scene's expansion, made on first use; find() makes none. */
  static InstanceExpansion *get(Scene *scene);
  static InstanceExpansion *find(Scene *scene);

  /* Statistics: the scene objects all arrays placed, how many of them are nested (the kernel places them), and the
   * placements those stand for. */
  size_t num_placements() const;
  size_t num_nested() const;
  size_t num_nested_placements() const;
  /* The structures the nested ones have in the top level: an asset's objects share one. */
  size_t num_nested_structures() const;

  InstanceArray *create_array();
  InstanceGroup *create_group();
  /* Deletes the node; groups still holding it must drop it first. */
  void delete_array(Scene *scene, InstanceArray *array);
  void delete_group(Scene *scene, InstanceGroup *group);

  /* After changing an array, a group or a prototype: expand again in the next scene update. */
  void tag_update(Scene *scene);

  /* The scene objects made for an array placed at the top level (none for an array inside a group). */
  const vector<Object *> &placements(const InstanceArray *array) const;

  /* Every array's prototype object and every group's members, once each: the objects outside scene->objects whose
   * settings the placements copy. For a host that sets object settings after its own sync (Blender's light links into
   * USD proxies, USD Nodes plan 37 > D6); a change to one is picked up by the next expansion. */
  vector<Object *> prototype_objects() const;

  void generate(Scene *scene, Progress &progress) override;

  /* A nested object's bounds in world space (Object::compute_bounds); with `element_bounds`, also each level's elements'
   * in their parent's space, outer level first (Cycles' own BVH builds a BVH per level from them). */
  static BoundBox chain_bounds(const Object *object, vector<vector<BoundBox>> *element_bounds = nullptr);
  /* For an asset's levels: each of its traceable objects' bounds inside one element of the
   * innermost level, and the levels' elements' around all of them. */
  static void asset_bounds(const InstanceAsset *asset,
                           vector<std::pair<Object *, BoundBox>> &object_bounds,
                           vector<vector<BoundBox>> &element_bounds);

  /* A nested object's placements: their number, and their object-to-world transforms (the frame) in flattened order
   * (the light tree's emitters of an emissive one). */
  static size_t num_placements(const Object *object);
  static void placement_transforms(const Object *object, vector<Transform> &transforms);

  /* How many of a nested volume object's placements overlap another of them (up to `limit`): the volume stack depth
   * they may need, as Scene::get_volume_stack_size counts the objects that intersect another volume. */
  static int num_overlapping_placements(const Object *object, int limit);

  /* The kernel's instance tables (object_instance, instance_levels, instance_transforms, instance_colors) for the
   * nested objects (Object::instance_root), every object's entry. Called by the object manager. */
  static void device_update(DeviceScene *dscene, Scene *scene);

  /* Where each emissive nested object's emitters (one per placement) are in the light tree's table:
   * Object::instance_light_offset and the kernel's object_instance light_offset. By the object manager with the
   * instance tables, and by the light manager before it writes the emitters: a shader edit that turns emission on
   * or off updates no object (USD Nodes plan 37 > A3: they were written before the table). */
  static void device_update_emitters(DeviceScene *dscene, Scene *scene);
  /* Whether an array is placed otherwise than it should be now (nested or expanded): the scene's conditions changed
   * without the arrays (the light tree, OSL, a shader's emission or volume). The scene tags the procedural then. */
  static bool nesting_changed(Scene *scene);

  /* Kernel features of the scene's instance arrays, before they are expanded (kernels load before procedurals
   * generate): INSTANCE_NESTING when the device may trace some nested, OBJECT_MOTION when an array moves. */
  static uint64_t kernel_features(const Scene *scene, bool use_motion);

 private:
  struct Level {
    const InstanceArray *array;
    size_t element;
  };
  /* The objects one element of an array places, through its subtree. */
  static size_t placements_per_element(const InstanceArray *array, size_t depth = 0);
  static void expand_element(const InstanceArray *array,
                             size_t element,
                             vector<Level> &chain,
                             const vector<Object *> &made,
                             size_t &used);
  static void place(Object *prototype, bool keep_color, const vector<Level> &chain, Object *object);
  bool subtree_modified(const InstanceArray *array) const;
  /* Placed as one nested object (else expanded, or not placed yet). */
  bool nested_now(const InstanceArray *array) const;

  /* Nested instancing (USD Nodes ADR 0082 › E2): whether the device traces instance arrays itself, and whether a root
   * array's chain is one it can trace (else its placements are made as objects). */
  static bool device_nests(const Scene *scene);
  static bool chain_can_nest(const Scene *scene, const InstanceArray *root);
  /* The root arrays to nest: those that can and are worth it (min_nested_placements), an asset's
   * together. */
  std::unordered_set<const InstanceArray *> arrays_to_nest(const Scene *scene) const;
  /* Whether a chain's object can share its structure with others at the same placements, and which
   * it can. */
  static bool chain_shares(const InstanceArray *root);
  static std::pair<uint64_t, uint64_t> chain_key(const InstanceArray *root);
  /* Puts the scene's nested objects into assets_ (Object::instance_asset). */
  void form_assets(Scene *scene);
  static BoundBox level_bounds(const InstanceArray *root,
                               BoundBox child,
                               const Object *object,
                               vector<vector<BoundBox>> *element_bounds);
  static const Object *chain_prototype(const InstanceArray *root);

  /* What the kernel's instance tables were made from. An update that only moves elements or objects (an object dragged
   * beside a forest) writes their transforms into the tables that are there: making them all again took 0.14 s for
   * 700 000 placements. */
  struct BuiltLevel {
    const InstanceArray *array;
    uint64_t revision;
    size_t count;
    bool keep_color;
    bool transforms_only; /* no motion, colours, attributes or ids of its own */
  };
  struct BuiltObject {
    const Object *object;
    const Geometry *geometry;
    int index;
    int levels_offset;
    const Object *asset; /* its asset's first object */
    bool emissive;
    bool instance_id;
    Transform tfm;
    vector<BuiltLevel> levels;
  };
  static vector<BuiltObject> describe(const Scene *scene);
  bool update_transforms(const vector<BuiltObject> &now, DeviceScene *dscene, const Scene *scene);
  vector<BuiltObject> built_;
  size_t built_num_objects_ = 0;

  vector<unique_ptr<InstanceArray>> arrays_;
  vector<unique_ptr<InstanceGroup>> groups_;
  vector<unique_ptr<InstanceAsset>> assets_;
  /* Per array: the scene objects it placed, when it is a root. */
  unordered_map<const InstanceArray *, vector<Object *>> placed_;
  vector<Object *> no_placements_;
};

CCL_NAMESPACE_END
