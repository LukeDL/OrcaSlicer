#include "ResinSupport.hpp"

#include <algorithm>
#include <cmath>

#include <boost/log/trivial.hpp>

#include "SupportCommon.hpp"
#include "SupportLayer.hpp"
#include "SupportParameters.hpp"

#include "../ClipperUtils.hpp"
#include "../Layer.hpp"
#include "../Model.hpp"
#include "../Print.hpp"
#include "../TriangleMesh.hpp"
#include "../TriangleMeshSlicer.hpp"

#include "../SLA/IndexedMesh.hpp"
#include "../SLA/JobController.hpp"
#include "../SLA/SupportPointGenerator.hpp"
#include "../SLA/SupportTree.hpp"

namespace Slic3r {

// The configured diameters are what the user asked for; the floors are what the nozzle
// can actually lay down. A 0.2 mm radius tip is a quarter of a 0.4 mm extrusion, and a
// pillar thinner than two extrusions cannot close into a loop.
static sla::SupportTreeConfig make_resin_support_cfg(const PrintObjectConfig &object_config,
                                                     double nozzle_diameter,
                                                     double extrusion_width)
{
    sla::SupportTreeConfig cfg;

    // In SLA the object hangs above the pad, in FFF it sits on the bed.
    cfg.object_elevation_mm = 0.;

    // The pinhead tip is the contact scar: keep it as small as the nozzle allows.
    cfg.head_front_radius_mm = std::max(0.5 * object_config.resin_support_tip_diameter.value,
                                        0.5 * nozzle_diameter);
    // Back radius drives the pillar, which has to survive the nozzle pushing it sideways
    // on every layer, unlike SLA where the load is tension downwards.
    cfg.head_back_radius_mm  = std::max(0.5 * object_config.resin_support_pillar_diameter.value,
                                        extrusion_width);
    // A tip wider than the pillar it sits on would invert the cone.
    cfg.head_front_radius_mm = std::min(cfg.head_front_radius_mm, cfg.head_back_radius_mm);
    // Keep the cone long enough to actually taper between the two radii.
    cfg.head_width_mm        = std::max(cfg.head_width_mm, 2. * (cfg.head_back_radius_mm - cfg.head_front_radius_mm));
    // The vertical clearance is applied to the sliced polygons below; the head itself
    // must not be driven into the model on top of that.
    cfg.head_penetration_mm  = 0.;

    cfg.max_bridge_length_mm = object_config.resin_support_max_bridge_length.value;

    return cfg;
}

bool generate_resin_support(PrintObject &print_object, const std::function<void()> &throw_on_cancel)
{
    const LayerPtrs &layers = print_object.layers();
    if (layers.size() < 2)
        return false;

    // The SLA generator works on the mesh in the same coordinate system the object was
    // sliced in: XY centered on the object, Z = 0 on the bed.
    TriangleMesh mesh = print_object.model_object()->raw_mesh();
    if (mesh.empty())
        return false;
    mesh.transform(print_object.trafo_centered());

    std::vector<ExPolygons> object_slices;
    std::vector<float>      slice_z;
    object_slices.reserve(layers.size());
    slice_z.reserve(layers.size());
    for (const Layer *layer : layers) {
        object_slices.emplace_back(layer->lslices);
        slice_z.emplace_back(float(layer->slice_z));
    }

    // Flows and gaps come from the same place the other support generators read them,
    // so the resin pillars obey the profile the user configured.
    SupportParameters support_params(print_object);
    support_params.with_sheath = true;
    const double extrusion_width = support_params.support_material_flow.width();
    const double nozzle_diameter = print_object.print()->config().nozzle_diameter.get_at(
        std::max(0, print_object.config().support_filament.value - 1));

    const sla::SupportTreeConfig cfg = make_resin_support_cfg(print_object.config(), nozzle_diameter, extrusion_width);

    // IndexedMesh only keeps a pointer to the triangle set, so `mesh` has to outlive it.
    sla::IndexedMesh emesh{mesh.its};

    sla::SupportPointGenerator::Config ptcfg;
    ptcfg.head_diameter = float(2. * cfg.head_front_radius_mm);
    ptcfg.no_force_inheritance = print_object.config().resin_support_layer_independent.value;
    ptcfg.density_relative = float(print_object.config().resin_support_point_density.value);
    ptcfg.minimal_distance = float(print_object.config().resin_support_min_point_distance.value);

    sla::SupportPointGenerator point_gen{emesh, ptcfg, throw_on_cancel, [](int) {}};
    // The generator samples the islands randomly. Seed it deterministically so that
    // slicing the same model twice yields the same supports.
    point_gen.seed(0);
    point_gen.execute(object_slices, slice_z);
    if (point_gen.output().empty()) {
        BOOST_LOG_TRIVIAL(info) << "Resin support: no support points generated.";
        return false;
    }

    sla::JobController ctl;
    ctl.cancelfn = throw_on_cancel;
    ctl.stopcondition = [] { return false; };

    sla::SupportableMesh sm{emesh, point_gen.output(), cfg};
    sla::SupportTree::UPtr tree = sla::SupportTree::create(sm, ctl);
    const indexed_triangle_set &support_mesh = tree->retrieve_mesh(sla::MeshType::Support);
    if (support_mesh.empty()) {
        BOOST_LOG_TRIVIAL(info) << "Resin support: support tree mesh is empty.";
        return false;
    }

    MeshSlicingParams mesh_slicing_params;
    mesh_slicing_params.mode = MeshSlicingParams::SlicingMode::Positive;
    std::vector<Polygons> support_slices = slice_mesh(support_mesh, slice_z, mesh_slicing_params, throw_on_cancel);

    // Drop slivers the extruder could not print anyway, same threshold organic supports use.
    const double tiny_area = 0.1 * sqr(scaled<double>(nozzle_diameter));

    // Horizontal clearance to the model, and the vertical gap the object is lifted by
    // above whatever supports it. The SLA generator deliberately fuses the pinhead to the
    // surface, which in FFF would weld the support to the part.
    const coord_t xy_distance = scaled<coord_t>(print_object.config().support_object_xy_distance.value);
    const coordf_t z_gap = print_object.slicing_parameters().gap_support_object;

    SupportGeneratorLayerStorage layer_storage;
    SupportGeneratorLayersPtr    intermediate_layers;
    for (size_t i = 0; i < support_slices.size() && i < layers.size(); ++ i) {
        Polygons &polygons = support_slices[i];
        if (polygons.empty())
            continue;

        // Everything the model occupies from this layer up to the gap has to stay clear,
        // so the topmost pinhead stops short of the surface instead of touching it.
        Polygons clearance = to_polygons(layers[i]->lslices);
        for (size_t j = i + 1; j < layers.size() && layers[j]->print_z <= layers[i]->print_z + z_gap + EPSILON; ++ j)
            append(clearance, to_polygons(layers[j]->lslices));
        if (xy_distance > 0)
            clearance = offset(union_(clearance), float(xy_distance));

        polygons = diff_clipped(polygons, clearance, ApplySafetyOffset::Yes);
        polygons.erase(std::remove_if(polygons.begin(), polygons.end(),
            [tiny_area](const Polygon &poly) { return std::abs(poly.area()) < tiny_area; }), polygons.end());
        if (polygons.empty())
            continue;

        SupportGeneratorLayer &layer = layer_storage.allocate_unguarded(SupporLayerType::Base);
        layer.print_z  = layers[i]->print_z;
        layer.bottom_z = layers[i]->bottom_z();
        layer.height   = layers[i]->height;
        layer.polygons = union_(polygons);
        intermediate_layers.emplace_back(&layer);

        throw_on_cancel();
    }

    if (intermediate_layers.empty()) {
        BOOST_LOG_TRIVIAL(info) << "Resin support: support mesh did not produce any printable slice.";
        return false;
    }

    // No interface layers yet. generate_raft_base() is called for its other job: with no
    // raft configured it expands the bottom-most support layer by raft_first_layer_expansion,
    // trimmed against the object and its brim, which is what gives each pillar a footprint
    // on the bed. A raft is still routed to the other generators by the caller, so the
    // returned raft layers are only ever empty here.
    const SupportGeneratorLayersPtr no_layers;
    SupportGeneratorLayersPtr raft_layers = generate_raft_base(print_object, support_params,
        print_object.slicing_parameters(), no_layers, no_layers, no_layers, intermediate_layers, layer_storage);

    generate_support_layers(print_object, raft_layers, no_layers, no_layers, intermediate_layers, no_layers, no_layers);
    generate_support_toolpaths(print_object.support_layers(), print_object.config(), support_params,
        print_object.slicing_parameters(), raft_layers, no_layers, no_layers, intermediate_layers, no_layers, no_layers);

    BOOST_LOG_TRIVIAL(info) << "Resin support: " << point_gen.output().size() << " support points, "
                            << intermediate_layers.size() << " support layers.";
    return true;
}

} // namespace Slic3r
