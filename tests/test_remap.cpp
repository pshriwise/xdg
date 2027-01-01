#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>

#include "xdg/mesh_manager_interface.h"
#include "xdg/fmt_formatters.h"
#include "xdg/xdg.h"

#include "particle_sim.h"
#include "walk_elements.h"
#include "util.h"

using namespace xdg;

struct RegularizedHexH5M {
  static constexpr auto mesh_interface = MeshLibrary::MOAB;
  static constexpr std::string_view filename = "regularized_hex_mesh.h5m";
  static constexpr int num_elements = 1000;
  static constexpr int vertices_per_element = 8;
};

struct RegularizedTetH5M {
  static constexpr auto mesh_interface = MeshLibrary::MOAB;
  static constexpr std::string_view filename = "regularized_tet_mesh.h5m";
  static constexpr int num_elements = 12000;
  static constexpr int vertices_per_element = 4;
};

struct RegularizedHexEXO {
  static constexpr auto mesh_interface = MeshLibrary::LIBMESH;
  static constexpr std::string_view filename = "regularized_hex_mesh.exo";
  static constexpr int num_elements = 1000;
  static constexpr int vertices_per_element = 8;
};

struct RegularizedTetEXO {
  static constexpr auto mesh_interface = MeshLibrary::LIBMESH;
  static constexpr std::string_view filename = "regularized_tet_mesh.exo";
  static constexpr int num_elements = 12000;
  static constexpr int vertices_per_element = 4;
};

TEMPLATE_TEST_CASE("Test Element Remapping", "[remap]",
                   RegularizedHexH5M, RegularizedTetH5M, RegularizedHexEXO, RegularizedTetEXO)
{
  constexpr auto mesh_backend = TestType::mesh_interface;
  check_mesh_library_supported(mesh_backend);

  DYNAMIC_SECTION(fmt::format("Backend = {}", mesh_backend))
  {
    std::shared_ptr<XDG> xdg = XDG::create(mesh_backend, RTLibrary::EMBREE);
    const auto mesh_manager = xdg->mesh_manager();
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

    // The centroid is strictly inside this tetrahedral or regular hexahedral element.
    const auto vertices = mesh_manager->element_vertices(reference_element);
    REQUIRE(vertices.size() == TestType::vertices_per_element);
    Position point {0.0, 0.0, 0.0};
    for (const auto& vertex : vertices) point += vertex;
    point /= static_cast<double>(vertices.size());

    mesh_manager->remap_element_subdomains(custom_mapping);
    mesh_manager->parse_metadata();

    // Ensure that the reference element belongs to the expected volume after remapping.
    const auto remapped_elements = mesh_manager->get_volume_elements(volume);
    REQUIRE(std::find(remapped_elements.begin(), remapped_elements.end(), reference_element)
            != remapped_elements.end());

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
}
