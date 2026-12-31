// stl includes
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// testing includes
#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

// MOAB includes
#include "moab/Interface.hpp"
#include "moab/Range.hpp"
#include "moab/Types.hpp"

// xdg includes
#include "xdg/mesh_manager_interface.h"
#include "xdg/moab/mesh_manager.h"
#include "xdg/xdg.h"

#include "util.h"
#include "particle_sim.h"
#include "walk_elements.h"

using namespace xdg;
using namespace xdg::test;

TEST_CASE("Test MOAB Initialization")
{
  std::unique_ptr<MeshManager> mesh_manager = std::make_unique<MOABMeshManager>();

  mesh_manager->load_file("pwr_pincell.h5m");
  mesh_manager->init();

  REQUIRE(mesh_manager->num_volumes() == 4);
  REQUIRE(mesh_manager->num_surfaces() == 12);

  // create the implicit complement volume
  mesh_manager->create_implicit_complement();
  REQUIRE(mesh_manager->num_volumes() == 5);

  // parse metadata
  mesh_manager->parse_metadata();

  std::map<MeshID, std::string> material_exp_results =
    {
      {1, "UO2 (2.4%)"},
      {2, "Zircaloy"},
      {3, "Hot borated water"},
      {4, "void"},
      {5, "void"}
    };

  for (auto volume : mesh_manager->volumes()) {
    auto prop = mesh_manager->get_volume_property(volume, PropertyType::MATERIAL);
    REQUIRE(prop.type == PropertyType::MATERIAL);
    REQUIRE(material_exp_results[volume] == prop.value);
  }

  std::vector reflecting_surface_ids {2, 3, 14, 15, 17, 18};
  for (auto surface : reflecting_surface_ids) {
    auto prop = mesh_manager->get_surface_property(surface, PropertyType::BOUNDARY_CONDITION);
    REQUIRE(prop.value == "reflecting");
  }

  // none of the volumes in this model should contain volumetric elements
  for (auto volume : mesh_manager->volumes()) {
    REQUIRE(mesh_manager->num_volume_elements(volume) == 0);
  }
}

TEST_CASE("Test MOAB Reset", "[moab][reset]")
{
  auto mesh_manager = std::make_unique<MOABMeshManager>();
  mesh_manager->load_file("single-tet.h5m");
  mesh_manager->init();
  mesh_manager->parse_metadata();

  auto* moab = mesh_manager->moab_interface();
  const auto direct_access = mesh_manager->mb_direct();
  moab::Range entities_before;
  REQUIRE(moab->get_entities_by_handle(0, entities_before) == moab::MB_SUCCESS);
  REQUIRE_FALSE(mesh_manager->volumes().empty());
  REQUIRE_FALSE(mesh_manager->surfaces().empty());
  REQUIRE_FALSE(direct_access->element_data().entity_range.empty());
  REQUIRE_FALSE(direct_access->vertex_data().vertex_range.empty());
  const MeshID volume = mesh_manager->volumes().front();

  // Exercise the override through the base interface.
  MeshManager& base = *mesh_manager;
  base.reset();

  CHECK(base.volumes().empty());
  CHECK(base.surfaces().empty());
  CHECK(base.implicit_complement() == ID_NONE);
  CHECK_FALSE(base.volume_has_property(volume, PropertyType::MATERIAL));
  CHECK(direct_access->element_data(VolumeElementType::TET).entity_range.empty());
  CHECK(direct_access->element_data(VolumeElementType::HEX).entity_range.empty());
  CHECK(direct_access->vertex_data().vertex_range.empty());
  CHECK(mesh_manager->moab_interface() == moab);
  CHECK(mesh_manager->mb_direct() == direct_access);

  moab::Range entities_after;
  REQUIRE(moab->get_entities_by_handle(0, entities_after) == moab::MB_SUCCESS);
  CHECK(entities_after == entities_before);

  // Reset is repeatable and direct-access data can be rebuilt from the same mesh.
  base.reset();
  direct_access->setup();
  CHECK(direct_access->element_data().entity_range.size() == 1);
  CHECK(direct_access->vertex_data().vertex_range.size() == 4);
}

TEMPLATE_TEST_CASE("Test BVH Build", "[moab][bvh]",
                   Embree_Raytracer,
                   GPRT_Raytracer,
                   CuBQL_Raytracer)
{
  std::shared_ptr<MeshManager> mesh_manager = std::make_shared<MOABMeshManager>();

  mesh_manager->load_file("cube.h5m");
  mesh_manager->init();

  REQUIRE(mesh_manager->num_volumes() == 2);
  REQUIRE(mesh_manager->num_surfaces() == 6);

  constexpr auto rt_backend = TestType::value;

  DYNAMIC_SECTION(fmt::format("Backend = {}", rt_backend)) {
    check_ray_tracer_supported(rt_backend); // skip if backend not enabled at configuration time
    auto rti = create_raytracer(rt_backend);

    for (const auto& volume : mesh_manager->volumes()) {
      rti->register_volume(mesh_manager, volume);
    }
    REQUIRE(rti->num_registered_trees() == 2);
  }
}


TEMPLATE_TEST_CASE("Test Ray Fire MOAB", "[ray_tracer][moab]",
                   Embree_Raytracer,
                   GPRT_Raytracer,
                   CuBQL_Raytracer)
{
  constexpr auto rt_backend = TestType::value;

  DYNAMIC_SECTION(fmt::format("Backend = {}", rt_backend)) {
    check_ray_tracer_supported(rt_backend); // skip if backend not enabled at configuration time
    auto xdg = XDG::create(MeshLibrary::MOAB, rt_backend);
    REQUIRE(xdg->mesh_manager()->mesh_library() == MeshLibrary::MOAB);

    const auto& mm = xdg->mesh_manager();
    mm->load_file("cube.h5m");
    mm->init();
    xdg->prepare_raytracer();

    MeshID volume = mm->volumes()[0];

    Position origin {0.0, 0.0, 0.0};
    Direction dir {1.0, 0.0, 0.0};

    auto hit = xdg->ray_fire(volume, origin, dir);
    REQUIRE_THAT(hit.first, Catch::Matchers::WithinAbs(5.0, 1e-6));

    origin = {3.0, 0.0, 0.0};
    hit = xdg->ray_fire(volume, origin, dir);
    REQUIRE_THAT(hit.first, Catch::Matchers::WithinAbs(2.0, 1e-6));

    origin = {-10.0, 0.0, 0.0};
    hit = xdg->ray_fire(volume, origin, dir);
    REQUIRE_THAT(hit.first, Catch::Matchers::WithinAbs(15.0, 1e-6));

    origin = {0.0, 0.0, 0.0};
    REQUIRE(xdg->point_in_volume(volume, origin));
  }
}

TEST_CASE("MOAB Element Types")
{
  std::shared_ptr<XDG> xdg = XDG::create(MeshLibrary::MOAB);
  REQUIRE(xdg->mesh_manager()->mesh_library() == MeshLibrary::MOAB);
  const auto& mesh_manager = xdg->mesh_manager();
  mesh_manager->load_file("cube.h5m");
  mesh_manager->init();

  for (const auto surface: mesh_manager->surfaces()) {
    auto element_type = mesh_manager->get_surface_face_type(surface);
    REQUIRE(element_type == SurfaceFaceType::TRI); // Each surface should be made up of triangles
  }
}

TEMPLATE_TEST_CASE("TEST MOAB Find Element Method", "[moab][elements]",
                   Embree_Raytracer)
{
  constexpr auto rt_backend = TestType::value;

  DYNAMIC_SECTION(fmt::format("Backend = {}", rt_backend)) {
    check_ray_tracer_supported(rt_backend); // skip if backend not enabled at configuration time
    std::shared_ptr<XDG> xdg = XDG::create(MeshLibrary::MOAB, rt_backend);
    REQUIRE(xdg->mesh_manager()->mesh_library() == MeshLibrary::MOAB);
    const auto& mesh_manager = xdg->mesh_manager();
    mesh_manager->load_file("jezebel.h5m");
    mesh_manager->init();
    xdg->prepare_raytracer();

    MeshID volume = 1;
    REQUIRE(mesh_manager->num_volume_elements(1) == 10333);

    MeshID element = xdg->find_element(volume, {0.0, 0.0, 100.0});
    REQUIRE(element == ID_NONE); // should not find an element since the point is outside the volume

    element = xdg->find_element(volume, {0.0, 0.0, 0.0});
    REQUIRE(element != ID_NONE); // should find an element

    // test the next_element method
    auto next_element = xdg->mesh_manager()->next_element(element, {0.0, 0.0, 0.0}, {0.0, 0.0, 1.0});
    REQUIRE(next_element.first != ID_NONE);
    REQUIRE(next_element.second != INFTY);

    // test the walk_elements method
    auto walk_elements = xdg->mesh_manager()->walk_elements(element, {0.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, 100.0);
    // get the sum of the distances
    double distance = std::accumulate(walk_elements.begin(), walk_elements.end(), 0.0,
                                      [](double total, const auto& segment) { return total + segment.second; });
    REQUIRE(distance > 0.0);
    REQUIRE(distance <= 100.0);
    for (const auto& segment : walk_elements) {
      REQUIRE(segment.first != ID_NONE);
      REQUIRE(segment.second >= 0.0);
    }
  }
}

TEMPLATE_TEST_CASE("TEST MOAB Raytrace Quads", "[moab][faces][quads]",
                   Embree_Raytracer)
{
  constexpr auto rt_backend = TestType::value;

  DYNAMIC_SECTION(fmt::format("Backend = {}", rt_backend)) {
    check_ray_tracer_supported(rt_backend); // skip if backend not enabled at configuration time
    std::shared_ptr<XDG> xdg = XDG::create(MeshLibrary::MOAB, rt_backend);
    REQUIRE(xdg->mesh_manager()->mesh_library() == MeshLibrary::MOAB);
    const auto& mesh_manager = xdg->mesh_manager();
    mesh_manager->load_file("jezebel-quads.h5m");
    mesh_manager->init();
    xdg->prepare_raytracer();

    // should have two volumes including the implicit complement
    REQUIRE(mesh_manager->num_volumes() == 2);
    REQUIRE(mesh_manager->num_volume_faces(1) == 2400);
    REQUIRE(mesh_manager->num_surfaces() == 1);
    REQUIRE(mesh_manager->num_surface_faces(1) == 2400);

    MeshID volume = 1;
    Position origin {0.0, 0.0, 0.0};
    Direction dir {1.0, 0.0, 0.0};

    // fire rays in random directions and verify that we get a hit at
    // approximately the expected distance of 6.3849 (the radius of the sphere)
    for (int i = 0; i < 10; ++i) {
      dir = rand_dir();
      auto hit = xdg->ray_fire(volume, origin, dir);
      REQUIRE_THAT(hit.first, Catch::Matchers::WithinAbs(6.3849, 1e-2));
      REQUIRE(hit.second != ID_NONE);
    }
  }
}

TEMPLATE_TEST_CASE("MOAB Multi-volume quad raytrace", "[ray_tracer][moab][faces][quads]",
                   Embree_Raytracer)
{
  constexpr auto rt_backend = TestType::value;
  check_ray_tracer_supported(rt_backend);

  std::shared_ptr<XDG> xdg = XDG::create(MeshLibrary::MOAB, rt_backend);
  REQUIRE(xdg->mesh_manager()->mesh_library() == MeshLibrary::MOAB);
  const auto& mesh_manager = xdg->mesh_manager();
  mesh_manager->load_file("cyl-brick-quads.h5m");
  mesh_manager->init();
  xdg->prepare_raytracer();

  // should have two volumes including the implicit complement
  REQUIRE(mesh_manager->num_volumes() == 3);
  REQUIRE(mesh_manager->num_surfaces() == 12);

  MeshID volume = 1;
  Position origin {0.0, 0.0, 0.0};
  Direction dir {0.0, 0.0, -1.0};

  auto hit = xdg->ray_fire(volume, origin, dir);
  REQUIRE_THAT(hit.first, Catch::Matchers::WithinAbs(7.5, 1e-6));
  REQUIRE(hit.second != ID_NONE);

  dir = {0.0, 0.0, 1.0};
  hit = xdg->ray_fire(volume, origin, dir);
  REQUIRE_THAT(hit.first, Catch::Matchers::WithinAbs(7.5, 1e-6));
  REQUIRE(hit.second != ID_NONE);
}


struct JezebelH5M {
  static constexpr std::string_view filename = "jezebel.h5m";
  static constexpr int32_t num_elements = 10333;
  static constexpr int32_t num_faces = 1276;
  static constexpr int32_t num_vertices = 2067;
};
struct JezebelQuadsH5M {
  static constexpr std::string_view filename = "jezebel-quads.h5m";
  static constexpr int32_t num_elements = 36800;
  static constexpr int32_t num_faces = 2415;
  static constexpr int32_t num_vertices = 38085;
};
struct CylBrickH5M {
  static constexpr std::string_view filename = "cyl-brick.h5m";
  static constexpr int32_t num_elements = 0;
  static constexpr int32_t num_faces = 2474;
  static constexpr int32_t num_vertices = 1580;
};
struct CylBrickQuadsH5M {
  static constexpr std::string_view filename = "cyl-brick-quads.h5m";
  static constexpr int32_t num_elements = 0;
  static constexpr int32_t num_faces = 20478;
  static constexpr int32_t num_vertices = 196869;
};

TEMPLATE_TEST_CASE("MOAB Element ID and Index Mapping", "[moab][mapping]",
                   JezebelH5M,
                   JezebelQuadsH5M)
{
  std::string filename {TestType::filename};

  // test mapping for contiguous MOAB IDs using jezebel model
  DYNAMIC_SECTION("Model: " << filename) {
    {
      std::shared_ptr<XDG> xdg = XDG::create(MeshLibrary::MOAB);
      REQUIRE(xdg->mesh_manager()->mesh_library() == MeshLibrary::MOAB);
      const auto& mesh_manager = xdg->mesh_manager();
      mesh_manager->load_file(filename);
      mesh_manager->init();

      size_t num_elements = mesh_manager->num_volume_elements();
      REQUIRE(num_elements == TestType::num_elements);

      for (size_t idx = 0; idx < num_elements; ++idx) {
        MeshID element_id = mesh_manager->element_id(idx);
        // MOAB element IDs start at 1 and, for this model, are contiguous
        REQUIRE(element_id == idx + 1);
        int mapped_idx = mesh_manager->element_index(element_id);
        REQUIRE(mapped_idx == static_cast<int>(idx));
      }

      size_t num_vertices = mesh_manager->num_vertices();
      REQUIRE(num_vertices == TestType::num_vertices);
      for (size_t idx = 0; idx < num_vertices; ++idx) {
        MeshID vertex_id = mesh_manager->vertex_id(idx);
        // MOAB vertex IDs start at 1 and, for this model, are contiguous
        REQUIRE(vertex_id == idx + 1);
        int mapped_idx = mesh_manager->vertex_index(vertex_id);
        REQUIRE(mapped_idx == static_cast<int>(idx));
      }
    }

    // test mapping for non-contiguous MOAB IDs via modification
    {
      std::shared_ptr<MOABMeshManager> mesh_manager = std::make_shared<MOABMeshManager>();
      mesh_manager->load_file(filename);

      moab::Interface* mbi = mesh_manager->moab_interface();

      // create gaps in the intrinsic ID space by deleteing some elements
      moab::Range element_range;
      mbi->get_entities_by_type(0, moab::MBTET, element_range);
      moab::Range hex_range;
      mbi->get_entities_by_type(0, moab::MBHEX, hex_range);
      element_range.merge(hex_range);

      int next_id = 0;
      std::vector<MeshID> modified_ids;
      for (const auto& elem : element_range) {
        if (next_id % 100 == 0) {
          mbi->delete_entities(&elem, 1);
          next_id++;
          continue;
        }
        next_id ++;
        modified_ids.push_back(mbi->id_from_handle(elem));
      }

      mesh_manager->init();

      size_t num_elements = mesh_manager->num_volume_elements();
      REQUIRE(num_elements == modified_ids.size());
      for (size_t idx = 0; idx < num_elements; ++idx) {
        MeshID expected_id = modified_ids[idx];
        MeshID element_id = mesh_manager->element_id(idx);
        REQUIRE(element_id == expected_id);
        int mapped_idx = mesh_manager->element_index(element_id);
        REQUIRE(mapped_idx == static_cast<int>(idx));
      }

    }

    {
      std::shared_ptr<MOABMeshManager> mesh_manager = std::make_shared<MOABMeshManager>();
      mesh_manager->load_file(filename);

      moab::Interface* mbi = mesh_manager->moab_interface();

      moab::Range vertex_range;
      mbi->get_entities_by_type(0, moab::MBVERTEX, vertex_range);
      std::vector<MeshID> modified_vertex_ids;
      int next_id = 0;
      for (const auto& vertex : vertex_range) {
        if (next_id % 50 == 0) {
          // delete any elements adjacent to this vertex to avoid dangling references
          moab::Range adj_elems;
          mbi->get_adjacencies(&vertex, 1, 3, true, adj_elems);
          for (const auto& adj_elem : adj_elems) {
            mbi->delete_entities(&adj_elem, 1);
          }
          mbi->delete_entities(&vertex, 1);
          next_id++;
          continue;
        }
        modified_vertex_ids.push_back(mbi->id_from_handle(vertex));
        next_id++;
      }

      mesh_manager->init();

      size_t num_vertices = mesh_manager->num_vertices();
      REQUIRE(num_vertices == modified_vertex_ids.size());
      for (size_t idx = 0; idx < num_vertices; ++idx) {
        MeshID expected_id = modified_vertex_ids[idx];
        MeshID vertex_id = mesh_manager->vertex_id(idx);
        REQUIRE(vertex_id == expected_id);
        int mapped_idx = mesh_manager->vertex_index(vertex_id);
        REQUIRE(mapped_idx == static_cast<int>(idx));
      }
    }
  }
}


TEMPLATE_TEST_CASE("Test MOAB Transport", "[moab][transport]",
                   JezebelH5M,
                   JezebelQuadsH5M,
                   CylBrickH5M,
                   CylBrickQuadsH5M)
{
  std::string filename {TestType::filename};

  DYNAMIC_SECTION("Model: " << filename) {
    std::shared_ptr<XDG> xdg = XDG::create(MeshLibrary::MOAB);
    REQUIRE(xdg->mesh_manager()->mesh_library() == MeshLibrary::MOAB);
    const auto& mesh_manager = xdg->mesh_manager();
    mesh_manager->load_file(filename);
    mesh_manager->init();
    mesh_manager->parse_metadata();
    xdg->prepare_raytracer();

    SimulationData sim_data;
    sim_data.xdg_ = xdg;
    sim_data.n_particles_ = 1000;
    sim_data.mfp_ = 0.5;
    sim_data.verbose_particles_ = false;
    sim_data.implicit_complement_is_graveyard_ = true;
    transport_particles(sim_data);
  }
}


TEST_CASE("Test Hex Point Location Jezebel Quads")
{
  std::shared_ptr<XDG> xdg = XDG::create(MeshLibrary::MOAB);
  xdg->mesh_manager()->mesh_library();
  REQUIRE(xdg->mesh_manager()->mesh_library() == MeshLibrary::MOAB);
  const auto& mesh_manager = xdg->mesh_manager();
  mesh_manager->load_file("jezebel-quads.h5m");
  mesh_manager->init();
  xdg->prepare_raytracer();

  Position inside {0.0, 0.0, 0.0};
  REQUIRE(xdg->find_element(inside) != ID_NONE);

  Position outside {0.0, 0.0, 100.0};
  REQUIRE(xdg->find_element(outside) == ID_NONE);
}

TEST_CASE("Test Hex Element Walk Jezebel Quads")
{
  std::shared_ptr<XDG> xdg = XDG::create(MeshLibrary::MOAB);
  xdg->mesh_manager()->mesh_library();
  REQUIRE(xdg->mesh_manager()->mesh_library() == MeshLibrary::MOAB);
  const auto& mesh_manager = xdg->mesh_manager();
  mesh_manager->load_file("jezebel-quads.h5m");
  mesh_manager->init();
  xdg->prepare_raytracer();

  Position inside {0.0, 0.0, 0.0};
  MeshID start_element = xdg->find_element(inside);
  REQUIRE(start_element != ID_NONE);

  std::mt19937 gen(42);
  std::uniform_real_distribution<double> dist(-1.0, 1.0);
  Direction u;
  do {
    u = {dist(gen), dist(gen), dist(gen)};
  } while (u.length() == 0.0);
  u.normalize();

  double distance = mesh_manager->global_bounding_box().max_chord_length() * 0.1;
  if (distance <= 0.0) distance = 1.0;

  auto segments = mesh_manager->walk_elements(start_element, inside, u, distance);
  REQUIRE_FALSE(segments.empty());
  REQUIRE(segments.front().first == start_element);

  double total_length = std::accumulate(segments.begin(), segments.end(), 0.0,
    [](double sum, const std::pair<MeshID, double>& segment) {
      return sum + segment.second;
    });
  REQUIRE(total_length >= 0.0);
  REQUIRE(total_length <= distance + 1e-6);
}

struct RegularizedHexH5M {
  static constexpr std::string_view filename = "regularized_hex_mesh.h5m";
  static constexpr const char* output_filename = "remapped_hex_mesh.h5m";
  static constexpr int num_elements = 1000;
  static constexpr int vertices_per_element = 8;
};

struct RegularizedTetH5M {
  static constexpr std::string_view filename = "regularized_tet_mesh.h5m";
  static constexpr const char* output_filename = "remapped_tet_mesh.h5m";
  static constexpr int num_elements = 12000;
  static constexpr int vertices_per_element = 4;
};

TEMPLATE_TEST_CASE("Test MOAB Element Remapping", "[moab][remap]",
                   RegularizedHexH5M, RegularizedTetH5M)
{
  auto mesh_manager = std::make_shared<MOABMeshManager>();
  mesh_manager->load_file(std::string(TestType::filename));
  mesh_manager->init();
  mesh_manager->parse_metadata();

  REQUIRE(mesh_manager->num_volumes() == 2);
  const auto num_elements = mesh_manager->num_volume_elements();
  REQUIRE(num_elements == TestType::num_elements);

  // Partition by centroid into a 3 x 2 x 2 grid of contiguous blocks.
  // Spatial grouping makes the remapped interfaces easy to inspect visually.
  const auto bounds = mesh_manager->global_bounding_box();
  const auto widths = bounds.width();
  // Align sections with cell boundaries so elements in the same region stay together.
  // These values are specific to the meshes used in this test.
  const double x_lower_split = bounds.min_x + 0.3 * widths.x;
  const double x_upper_split = bounds.min_x + 0.7 * widths.x;

  std::unordered_map<MeshID, MeshID> custom_mapping;
  std::map<MeshID, int> expected_counts;

  MeshID reference_element = ID_NONE;
  for (MeshIndex index = 0; index < num_elements; ++index) {
    const MeshID element = mesh_manager->element_id(index);
    const auto vertices = mesh_manager->element_vertices(element);
    Position center {0.0, 0.0, 0.0};
    for (const auto& vertex : vertices) center += vertex;
    center /= static_cast<double>(vertices.size());

    const int ix = center.x < x_lower_split ? 0 : (center.x < x_upper_split ? 1 : 2);
    const int iy = std::clamp(static_cast<int>(2 * (center.y - bounds.min_y) / widths.y), 0, 1);
    const int iz = std::clamp(static_cast<int>(2 * (center.z - bounds.min_z) / widths.z), 0, 1);
    // Determine to which subdomain this element belongs based on which region
    // of the grid its centroid falls into.
    const MeshID subdomain = 1 + ix + 3 * iy + 6 * iz;

    custom_mapping[element] = subdomain;
    ++expected_counts[subdomain];
    if (subdomain == 12) reference_element = element;
  }

  // Select an element in the final block and confirm its assignment will be
  // different than it originally was
  REQUIRE(reference_element != ID_NONE);
  const MeshID volume = custom_mapping.at(reference_element);
  MeshID original_volume = ID_NONE;
  for (auto candidate : mesh_manager->volumes()) {
    const auto elements = mesh_manager->get_volume_elements(candidate);
    if (std::find(elements.begin(), elements.end(), reference_element) != elements.end()) {
      original_volume = candidate;
      break;
    }
  }
  REQUIRE(original_volume != ID_NONE);
  REQUIRE(volume != original_volume);

  // Ensure that the reference element is still part of the expected volume after remapping
  const auto remapped_elements = mesh_manager->get_volume_elements(volume);
  REQUIRE(std::find(remapped_elements.begin(), remapped_elements.end(), reference_element)
          != remapped_elements.end());

  // The centroid is strictly inside this tetrahedral or regular hexahedral element.
  const auto vertices = mesh_manager->element_vertices(reference_element);
  REQUIRE(vertices.size() == TestType::vertices_per_element);
  Position point {0.0, 0.0, 0.0};
  for (const auto& vertex : vertices) point += vertex;
  point /= static_cast<double>(vertices.size());

  mesh_manager->remap_subdomains(custom_mapping);
  mesh_manager->parse_metadata();

  // Verify that the number of volumes and volume elements matches expectations after remapping
  REQUIRE(mesh_manager->num_volumes() == 13);
  CHECK(mesh_manager->num_volume_elements() == num_elements);
  for (MeshID volume_id = 1; volume_id <= 12; ++volume_id) {
    REQUIRE(expected_counts.at(volume_id) > 0);
    REQUIRE(mesh_manager->num_volume_elements(volume_id) == expected_counts.at(volume_id));

    // Each block is convex, so an outward normal points away from its center.
    const auto center = mesh_manager->volume_bounding_box(volume_id).center();
    for (auto surface : mesh_manager->get_volume_surfaces(volume_id)) {
      const auto sense = mesh_manager->surface_sense(surface, volume_id);
      REQUIRE((sense == Sense::FORWARD || sense == Sense::REVERSE));
      for (auto face : mesh_manager->get_surface_faces(surface)) {
        auto normal = mesh_manager->face_normal(face);
        if (sense == Sense::REVERSE) normal *= -1.0;
        const auto face_center = mesh_manager->face_bounding_box(face).center();
        INFO("Volume " << volume_id << ", surface " << surface << ", face " << face);
        REQUIRE(normal.dot(face_center - center) > 0.0);
      }
    }
  }

  auto xdg = std::make_shared<XDG>(mesh_manager);
  xdg->prepare_raytracer();
  REQUIRE(xdg->find_element(point) == reference_element);
  REQUIRE(xdg->find_element(volume, point) == reference_element);

  const MeshID other_volume = (volume % 12) + 1;
  REQUIRE(xdg->find_element(other_volume, point) == ID_NONE);

  // TRANSPORT TESTING
  SECTION("Transport through remapped surface mesh") {
    SimulationData sim_data;
    sim_data.xdg_ = xdg;
    sim_data.n_particles_ = 1000;
    sim_data.mfp_ = 2.0;
    // Avoid starting on the y = 0 and z = 0 interfaces between blocks.
    sim_data.source_position_ = {0.5, 0.5, 0.5};
    sim_data.implicit_complement_is_graveyard_ = true;
    transport_particles(sim_data);

    REQUIRE(sim_data.cell_tracks.size() == 12);
    for (const auto& [cell, distance] : sim_data.cell_tracks) {
      INFO("Transport volume " << cell);
      REQUIRE(cell >= 1);
      REQUIRE(cell <= 12);
      REQUIRE(std::isfinite(distance));
      REQUIRE(distance > 0.0);
    }
  }
  SECTION("Transport through remapped volumetric mesh") {
    REQUIRE(xdg->mesh_manager()->num_volume_elements() == num_elements);

    WalkElementsContext context;
    context.xdg_ = xdg;
    context.n_threads_ = 1;
    context.n_particles_ = 1000;
    context.mean_free_path_ = 2.0;
    context.verbose_ = false;
    context.quiet_ = true;

    std::map<MeshID, int> volume_crossings;
    int internal_crossings = 0;
    int interface_crossings = 0;
    int mesh_exits = 0;
    int completed_particles = 0;
    context.on_element_crossing_ = [&](MeshID element, MeshID next, double distance) {
      INFO("Element " << element << ", next element " << next);
      REQUIRE(std::isfinite(distance));
      REQUIRE(distance >= 0.0);
      const auto volume = custom_mapping.at(element);
      ++volume_crossings[volume];
      if (next == ID_NONE) {
        ++mesh_exits;
      } else if (custom_mapping.at(next) == volume) {
        ++internal_crossings;
      } else {
        ++interface_crossings;
      }
    };
    context.on_particle_complete_ = [&](size_t, int events, double distance, int) {
      REQUIRE(events > 0);
      REQUIRE(std::isfinite(distance));
      REQUIRE(distance > 0.0);
      ++completed_particles;
    };

    srand48(42);
    walk_elements(context);
    REQUIRE(completed_particles == context.n_particles_);
    REQUIRE(mesh_exits == context.n_particles_);
    REQUIRE(internal_crossings > 0);
    REQUIRE(interface_crossings > 0);
    REQUIRE(volume_crossings.size() == 12);
  }
}
