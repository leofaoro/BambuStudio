// SPDX-License-Identifier: AGPL-3.0-only
// Plate and object tools for the native MCP server: plate_list, plate_select, plate_add, plate_rename,
// object_list, object_rename, object_delete, object_duplicate, object_transform, object_move_to_plate,
// object_set_filament, part_set_filament, object_split_to_parts, object_arrange and object_auto_orient.
// They drive Bambu Studio's own Plater,
// PartPlateList, ObjectList and Selection APIs and mirror the GUI menu/toolbar handlers. MCP plate,
// object, part and instance numbers are 1-based in arguments and results; every conversion to Bambu's 0-based
// indices happens at the API boundary below and is marked with a comment.

#include "McpPlateTools.hpp"

#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/Jobs/Job.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/Polygon.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>
#include <utility>
#include <unordered_map>
#include <vector>

namespace Slic3r::GUI::Mcp {
namespace {

using nlohmann::json;

// MCP plate numbers are 1-based; PartPlateList uses 0-based indices. Validates against the current
// plate count before anything changes.
int plate_index_0based(Plater& plater, const json& args, const char* key)
{
    const int number = args.at(key).get<int>();
    if (number < 1 || number > plater.get_partplate_list().get_plate_count())
        throw std::runtime_error("Plate number is outside the project: " + std::to_string(number));
    return number - 1;
}

// MCP object numbers are 1-based; Model::objects uses 0-based indices. Validates against the current
// object count before anything changes.
int object_index_0based(Plater& plater, const json& args, const char* key)
{
    const int number = args.at(key).get<int>();
    if (number < 1 || static_cast<size_t>(number) > plater.model().objects.size())
        throw std::runtime_error("Object number is outside the project: " + std::to_string(number));
    return number - 1;
}

// MCP instance numbers are 1-based; ModelObject::instances uses 0-based indices.
int instance_index_0based(const ModelObject& object, const json& args, const char* key)
{
    const int number = args.at(key).get<int>();
    if (number < 1 || static_cast<size_t>(number) > object.instances.size())
        throw std::runtime_error("Instance number is outside the object: " + std::to_string(number));
    return number - 1;
}

// MCP part numbers are 1-based indices into ModelObject::volumes, which is 0-based.
int part_index_0based(const ModelObject& object, const json& args, const char* key)
{
    const int number = args.at(key).get<int>();
    if (number < 1 || static_cast<size_t>(number) > object.volumes.size())
        throw std::runtime_error("Part number is outside the object: " + std::to_string(number));
    return number - 1;
}

const char* part_type_name(ModelVolumeType type)
{
    switch (type) {
        case ModelVolumeType::MODEL_PART: return "model_part";
        case ModelVolumeType::NEGATIVE_VOLUME: return "negative_volume";
        case ModelVolumeType::PARAMETER_MODIFIER: return "modifier";
        case ModelVolumeType::SUPPORT_BLOCKER: return "support_blocker";
        case ModelVolumeType::SUPPORT_ENFORCER: return "support_enforcer";
        default: return "other";
    }
}

json vec3_json(const Vec3d& value)
{
    return {value.x(), value.y(), value.z()};
}

// plate_list: every plate with its name, lock and slice state, and the objects standing on it.
// Read-only, so it is allowed while the project is busy.
json plate_list_result(Plater& plater)
{
    auto& plates = plater.get_partplate_list();
    const auto& objects = plater.model().objects;
    json result = {{"active_plate", plates.get_curr_plate_index() + 1},
                   {"busy", project_busy(plater)},
                   {"plates", json::array()}};
    for (int i = 0; i < plates.get_plate_count(); ++i) {
        PartPlate* plate = plates.get_plate(i);
        json entry = {{"plate", i + 1},
                      {"name", plate->get_plate_name()},
                      {"locked", plate->is_locked()},
                      {"sliced", plate->is_slice_result_valid()},
                      {"objects", json::array()}};
        for (const auto& [obj_idx, inst_idx] : plate->get_obj_and_inst_set()) {
            if (obj_idx < 0 || static_cast<size_t>(obj_idx) >= objects.size())
                continue;
            const ModelObject* object = objects[static_cast<size_t>(obj_idx)];
            if (inst_idx < 0 || static_cast<size_t>(inst_idx) >= object->instances.size())
                continue;
            entry["objects"].push_back({{"object", obj_idx + 1},
                                        {"instance", inst_idx + 1},
                                        {"name", object->name}});
        }
        result["plates"].push_back(std::move(entry));
    }
    return result;
}

// object_list: every project object with its filament slot, override count, instances and size.
// Read-only, so it is allowed while the project is busy.
json object_list_result(Plater& plater)
{
    auto& plates = plater.get_partplate_list();
    const auto& objects = plater.model().objects;
    json result = {{"objects", json::array()}};
    for (size_t oi = 0; oi < objects.size(); ++oi) {
        const ModelObject* object = objects[oi];
        json entry = {{"object", oi + 1},
                      {"name", object->name},
                      {"filament_slot", object->config.has("extruder") ? object->config.opt_int("extruder") : 0},
                      {"override_count", static_cast<int>(object->config.keys().size())},
                      {"parts", json::array()},
                      {"instances", json::array()}};
        for (size_t vi = 0; vi < object->volumes.size(); ++vi) {
            const ModelVolume* volume = object->volumes[vi];
            const int own_filament_slot = volume->config.has("extruder") ? volume->config.opt_int("extruder") : 0;
            json part = {{"part", static_cast<int>(vi) + 1},
                         {"name", volume->name},
                         {"type", part_type_name(volume->type())},
                         {"filament_slot", own_filament_slot > 0 ? json(own_filament_slot) : json()}};
            const BoundingBoxf3 part_box = volume->mesh().bounding_box();
            part["size_mm"] = vec3_json(volume->mesh().empty() ? Vec3d::Zero() : part_box.size());
            entry["parts"].push_back(std::move(part));
        }
        for (size_t ii = 0; ii < object->instances.size(); ++ii) {
            const ModelInstance* inst = object->instances[ii];
            // find_instance returns a 0-based plate index, or -1 when the instance stands on no plate.
            const int plate_idx = plates.find_instance(static_cast<int>(oi), static_cast<int>(ii));
            json instance = {{"instance", ii + 1}};
            if (plate_idx >= 0) {
                const PartPlate* plate = plates.get_plate(plate_idx);
                instance["plate"] = plate_idx + 1;
                instance["position_mm"] = vec3_json(inst->get_offset() - plate->get_origin());
            } else {
                instance["plate"] = 0;
                instance["position_mm"] = vec3_json(inst->get_offset());
            }
            instance["rotation_deg"] = vec3_json(Vec3d(Geometry::rad2deg(inst->get_rotation().x()),
                                                       Geometry::rad2deg(inst->get_rotation().y()),
                                                       Geometry::rad2deg(inst->get_rotation().z())));
            instance["scale"] = vec3_json(inst->get_scaling_factor());
            entry["instances"].push_back(std::move(instance));
        }
        if (!object->instances.empty()) {
            const BoundingBoxf3 box = object->instance_bounding_box(0);
            entry["size_mm"] = vec3_json(box.size());
        }
        result["objects"].push_back(std::move(entry));
    }
    return result;
}

// Refresh the object list the way the GUI does after a structural change: rebuild it from the model.
void refresh_object_list(GUI_App& app)
{
    if (ObjectList* object_list = app.obj_list())
        object_list->reload_all_plates();
}

// Apply one instance transform. Position is absolute relative to the instance's plate origin, rotation
// is relative (composed through a rotation matrix), and scale is uniform and absolute relative to the
// original mesh. The caller has validated the arguments and taken the snapshot.
void apply_instance_transform(Plater& plater, ModelObject& object, int obj_idx, int inst_idx, const json& args)
{
    auto& plates = plater.get_partplate_list();
    ModelInstance* inst = object.instances[static_cast<size_t>(inst_idx)];

    const bool has_x = args.contains("position_x_mm");
    const bool has_y = args.contains("position_y_mm");
    if (has_x || has_y) {
        const int plate_idx = plates.find_instance(obj_idx, inst_idx);
        const Vec3d origin = plate_idx >= 0 ? plates.get_plate(plate_idx)->get_origin() : Vec3d::Zero();
        Vec3d offset = inst->get_offset();
        if (has_x)
            offset.x() = origin.x() + args.at("position_x_mm").get<double>();
        if (has_y)
            offset.y() = origin.y() + args.at("position_y_mm").get<double>();
        inst->set_offset(offset);
    }

    const bool has_rx = args.contains("rotate_x_deg");
    const bool has_ry = args.contains("rotate_y_deg");
    const bool has_rz = args.contains("rotate_z_deg");
    if (has_rx || has_ry || has_rz) {
        Vec3d delta = Vec3d::Zero();
        if (has_rx)
            delta.x() = Geometry::deg2rad(args.at("rotate_x_deg").get<double>());
        if (has_ry)
            delta.y() = Geometry::deg2rad(args.at("rotate_y_deg").get<double>());
        if (has_rz)
            delta.z() = Geometry::deg2rad(args.at("rotate_z_deg").get<double>());
        const Transform3d composed = Geometry::rotation_transform(delta) * Geometry::rotation_transform(inst->get_rotation());
        inst->set_rotation(Geometry::extract_euler_angles(composed));
    }

    if (args.contains("scale_percent")) {
        const double percent = args.at("scale_percent").get<double>();
        if (percent < 1.0 || percent > 10000.0)
            throw std::runtime_error("scale_percent must be between 1 and 10000");
        const double factor = percent / 100.0;
        inst->set_scaling_factor(Vec3d(factor, factor, factor));
    }
}

} // namespace

// The shared busy state used by plate_list and by the mutating tools' refusal in run_project_tool:
// background slicing is running, the UI job worker is not idle, or a plate job (ArrangeJob/OrientJob)
// is running on Plater::priv::Jobs. The arrange/orient tools run on Plater::priv::Jobs, not the UI
// job worker, so is_any_job_running() must be included or plate_list would report busy=false while
// arrange is still moving objects.
bool project_busy(Plater& plater)
{
    return plater.is_background_process_slicing() || !plater.get_ui_job_worker().is_idle() ||
           plater.is_any_job_running();
}

bool is_plate_object_tool(const std::string& name)
{
    return name == "plate_list" || name == "object_list" || name == "plate_select" ||
           name == "plate_add" || name == "plate_rename" || name == "object_rename" ||
           name == "object_delete" || name == "object_duplicate" || name == "object_transform" ||
           name == "object_move_to_plate" || name == "object_set_filament" ||
           name == "part_set_filament" || name == "object_split_to_parts" ||
           name == "object_arrange" || name == "object_auto_orient";
}

bool plate_object_tool_is_read_only(const std::string& name)
{
    return name == "plate_list" || name == "object_list";
}

json run_plate_tool(GUI_App& app, Plater& plater, PresetBundle& bundle, const std::string& name, const json& args)
{
    if (name == "plate_list")
        return plate_list_result(plater);
    if (name == "object_list")
        return object_list_result(plater);

    if (name == "plate_select") {
        // MCP plate number is 1-based; Plater::select_plate takes a 0-based index. select_plate takes
        // its own "select partplate" snapshot and updates the slice context.
        const int index = plate_index_0based(plater, args, "plate");
        if (plater.select_plate(index) != 0)
            throw std::runtime_error("Bambu Studio could not select plate " + std::to_string(index + 1));
        return plate_list_result(plater);
    }

    if (name == "plate_add") {
        // PartPlateList::add_plate takes the "add partplate" snapshot, appends an empty plate and
        // selects it, mirroring the GUI add-plate button. Validate the name and the plate limit
        // first: PartPlateList::create_plate fails silently at MAX_PLATES_COUNT and
        // PartPlate::set_plate_name silently rejects illegal names with a warning dialog.
        auto& plates = plater.get_partplate_list();
        const int plate_count = plates.get_plate_count();
        if (plate_count >= static_cast<int>(PartPlateList::MAX_PLATES_COUNT))
            throw std::runtime_error("Bambu Studio allows at most " +
                                     std::to_string(PartPlateList::MAX_PLATES_COUNT) + " plates");
        std::string plate_name;
        if (args.contains("name")) {
            plate_name = args.at("name").get<std::string>();
            if (Plater::has_illegal_filename_characters(plate_name))
                throw std::runtime_error("Invalid plate name; the characters <>:/\\|?*\" and their HTML escape sequences are not allowed");
        }
        plates.add_plate();
        if (plates.get_plate_count() != plate_count + 1)
            throw std::runtime_error("Bambu Studio did not add a plate");
        if (!plate_name.empty())
            plates.get_curr_plate()->set_plate_name(plate_name);
        plater.set_plater_dirty(true);
        plater.update();
        return plate_list_result(plater);
    }

    if (name == "plate_rename") {
        const int index = plate_index_0based(plater, args, "plate");
        const std::string plate_name = args.at("name").get<std::string>();
        PartPlate* plate = plater.get_partplate_list().get_plate(index);
        // PartPlate::set_plate_name shows a warning dialog for illegal names and no-ops for the
        // current name: check both before taking the snapshot.
        if (Plater::has_illegal_filename_characters(plate_name))
            throw std::runtime_error("Invalid plate name; the characters <>:/\\|?*\" and their HTML escape sequences are not allowed");
        if (plate->get_plate_name() == plate_name)
            return plate_list_result(plater);
        Plater::TakeSnapshot snapshot(&plater, "Rename Plate");
        plate->set_plate_name(plate_name);
        plater.set_plater_dirty(true);
        refresh_object_list(app);
        return plate_list_result(plater);
    }

    if (name == "object_rename") {
        const int obj_idx = object_index_0based(plater, args, "object");
        const std::string object_name = args.at("name").get<std::string>();
        ModelObject* object = plater.model().objects[static_cast<size_t>(obj_idx)];
        // ObjectList::rename_item refuses illegal names with a warning dialog; renaming to the
        // current name changes nothing. Check both before taking the snapshot.
        if (Plater::has_illegal_filename_characters(object_name))
            throw std::runtime_error("Invalid object name; the characters <>:/\\|?*\" and their HTML escape sequences are not allowed");
        const bool volume_rename_pending = object->volumes.size() == 1 && object->volumes[0]->name != object_name;
        if (object->name == object_name && !volume_rename_pending)
            return object_list_result(plater);
        Plater::TakeSnapshot snapshot(&plater, "Rename Object");
        object->name = object_name;
        // Mirror the GUI: a single-volume object also renames its volume.
        if (object->volumes.size() == 1)
            object->volumes[0]->name = object->name;
        plater.set_plater_dirty(true);
        if (ObjectList* object_list = app.obj_list())
            object_list->sync_name_from_model(obj_idx, -1);
        return object_list_result(plater);
    }

    if (name == "object_delete") {
        const int obj_idx = object_index_0based(plater, args, "object");
        const ModelObject* object = plater.model().objects[static_cast<size_t>(obj_idx)];
        // delete_object_from_model shows a confirmation dialog for cut objects; MCP never shows a
        // dialog, so refuse a cut object instead.
        if (object->is_cut())
            throw std::runtime_error("Object " + std::to_string(obj_idx + 1) +
                                     " is part of a cut object; resolve the cut in Bambu Studio before deleting it");
        // delete_object_from_model takes the "Delete Object" snapshot, deletes the model, notifies the
        // plates, and refreshes the scene. delete_object_from_list removes the row, as the GUI delete does.
        if (!plater.delete_object_from_model(static_cast<size_t>(obj_idx), true))
            throw std::runtime_error("Bambu Studio did not delete object " + std::to_string(obj_idx + 1));
        if (ObjectList* object_list = app.obj_list())
            object_list->delete_object_from_list(static_cast<size_t>(obj_idx));
        plater.get_partplate_list().invalid_all_slice_result();
        plater.set_plater_dirty(true);
        return object_list_result(plater);
    }

    if (name == "object_duplicate") {
        const int obj_idx = object_index_0based(plater, args, "object");
        const int count = args.at("count").get<int>();
        if (count < 1 || count > 50)
            throw std::runtime_error("count must be between 1 and 50");
        ModelObject* object = plater.model().objects[static_cast<size_t>(obj_idx)];
        if (object->instances.empty())
            throw std::runtime_error("Object " + std::to_string(obj_idx + 1) + " has no instance to duplicate");
        // The GUI Clone action places each pasted object into the nearest empty grid cell whose step is
        // the first instance's convex-hull bounding box plus 1 mm. Mirror that placement on the source plate.
        auto& plates = plater.get_partplate_list();
        int source_plate_idx = -1;
        for (size_t ii = 0; ii < object->instances.size(); ++ii) {
            source_plate_idx = plates.find_instance(obj_idx, static_cast<int>(ii));
            if (source_plate_idx >= 0)
                break;
        }
        if (source_plate_idx < 0)
            source_plate_idx = plates.get_curr_plate_index();
        PartPlate* plate = plates.get_plate(source_plate_idx);
        const int previous_plate_idx = plates.get_curr_plate_index();
        const bool switched_plate = previous_plate_idx != source_plate_idx;
        if (switched_plate && plates.select_plate(source_plate_idx) != 0)
            throw std::runtime_error("Bambu Studio could not select plate " + std::to_string(source_plate_idx + 1));

        const BoundingBoxf3 fallback_volume = plate->get_build_volume();
        const BoundingBoxf3 safe_volume = plate->get_build_volume(true);
        const BoundingBoxf safe_area_2d(Vec2d(safe_volume.min.x(), safe_volume.min.y()),
                                        Vec2d(safe_volume.max.x(), safe_volume.max.y()));
        const coord_t safe_min_x = scale_(safe_area_2d.min.x());
        const coord_t safe_max_x = scale_(safe_area_2d.max.x());
        const coord_t safe_min_y = scale_(safe_area_2d.min.y());
        const coord_t safe_max_y = scale_(safe_area_2d.max.y());
        const BoundingBoxf3 source_bbox = object->instance_convex_hull_bounding_box(size_t(0));
        const bool in_current = plate->intersects(source_bbox);
        const Vec2d start_point = in_current
            ? Vec2d(source_bbox.center().x(), source_bbox.center().y())
            : Vec2d(fallback_volume.center().x(), fallback_volume.center().y());
        const Vec3d start_offset = in_current
            ? object->instances.front()->get_offset()
            : fallback_volume.center();
        const Vec2f step(source_bbox.size().x() + 1.0f, source_bbox.size().y() + 1.0f);
        std::vector<Vec2f> candidate_cells = Plater::get_empty_cells(step, safe_area_2d);
        std::stable_sort(candidate_cells.begin(), candidate_cells.end(),
                         [start_point](const Vec2f& lhs, const Vec2f& rhs) {
                             return (lhs.cast<double>() - start_point).norm() < (rhs.cast<double>() - start_point).norm();
                         });
        if (switched_plate)
            plates.select_plate(previous_plate_idx);

        auto instance_hull = [](const ModelObject& source_object, size_t instance_idx, const Vec3d& offset) {
            const ModelInstance* first_instance = source_object.instances.front();
            Geometry::Transformation base_transformation(first_instance->get_transformation());
            base_transformation.set_offset(Vec3d(0.0, 0.0, first_instance->get_offset().z()));
            const Polygon base_hull = source_object.convex_hull_2d(base_transformation.get_matrix());
            const ModelInstance* instance = source_object.instances[instance_idx];
            Geometry::Transformation transformation;
            transformation.set_offset(Vec3d(scale_(offset.x()), scale_(offset.y()), 0.0));
            transformation.set_rotation(Vec3d(0.0, 0.0,
                instance->get_rotation().z() - first_instance->get_rotation().z()));
            return base_hull.transform(transformation.get_matrix());
        };

        std::vector<Polygon> occupied_hulls;
        for (const auto& [occupied_obj_idx, occupied_inst_idx] : plate->get_obj_and_inst_set()) {
            if (occupied_obj_idx < 0 || static_cast<size_t>(occupied_obj_idx) >= plater.model().objects.size())
                continue;
            const ModelObject* occupied_object = plater.model().objects[static_cast<size_t>(occupied_obj_idx)];
            if (occupied_inst_idx < 0 || static_cast<size_t>(occupied_inst_idx) >= occupied_object->instances.size())
                continue;
            occupied_hulls.push_back(instance_hull(*occupied_object,
                                                   static_cast<size_t>(occupied_inst_idx),
                                                   occupied_object->instances[static_cast<size_t>(occupied_inst_idx)]->get_offset()));
        }

        const Vec3d anchor_offset = object->instances.front()->get_offset();
        std::vector<Vec3d> relative_offsets;
        relative_offsets.reserve(object->instances.size());
        for (const ModelInstance* instance : object->instances)
            relative_offsets.push_back(instance->get_offset() - anchor_offset);

        std::vector<Vec2f> empty_cells;
        std::vector<Polygon> placed_hulls;
        for (const Vec2f& candidate_cell : candidate_cells) {
            const Vec3d cell_offset(candidate_cell.x() + (start_offset.x() - start_point.x()),
                                    candidate_cell.y() + (start_offset.y() - start_point.y()),
                                    start_offset.z());
            std::vector<Polygon> copy_hulls;
            copy_hulls.reserve(relative_offsets.size());
            bool fits = true;
            for (size_t instance_idx = 0; instance_idx < relative_offsets.size(); ++instance_idx) {
                const Polygon copy_hull = instance_hull(*object, instance_idx, cell_offset + relative_offsets[instance_idx]);
                if (copy_hull.points.empty()) {
                    fits = false;
                    break;
                }
                const BoundingBox copy_bounds = get_extents(copy_hull);
                if (copy_bounds.min.x() < safe_min_x || copy_bounds.max.x() > safe_max_x ||
                    copy_bounds.min.y() < safe_min_y || copy_bounds.max.y() > safe_max_y ||
                    copy_hull.overlaps(occupied_hulls) || copy_hull.overlaps(placed_hulls)) {
                    fits = false;
                    break;
                }
                copy_hulls.push_back(copy_hull);
            }
            if (fits) {
                empty_cells.push_back(candidate_cell);
                placed_hulls.insert(placed_hulls.end(), copy_hulls.begin(), copy_hulls.end());
            }
        }
        if (empty_cells.size() < static_cast<size_t>(count))
            throw std::runtime_error("Only " + std::to_string(empty_cells.size()) +
                                     " copies fit on plate " + std::to_string(source_plate_idx + 1));

        Plater::TakeSnapshot snapshot(&plater, "Duplicate Object");
        std::vector<size_t> new_obj_idxs;
        new_obj_idxs.reserve(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i) {
            const Vec2f& empty_cell = empty_cells[static_cast<size_t>(i)];
            const Vec3d displacement(empty_cell.x() + (start_offset.x() - start_point.x()),
                                     empty_cell.y() + (start_offset.y() - start_point.y()),
                                     start_offset.z());
            ModelObject* copy = plater.model().add_object(*object);
            for (ModelVolume* volume : copy->volumes)
                if (volume->is_model_part())
                    volume->ensure_part_guid(true);
            for (size_t ii = 0; ii < copy->instances.size(); ++ii) {
                copy->instances[ii]->set_offset(displacement + relative_offsets[ii]);
            }
            copy->invalidate_bounding_box();
            copy->ensure_on_bed(false);
            plater.model().set_assembly_pos(copy);
            new_obj_idxs.push_back(plater.model().objects.size() - 1);
        }
        for (const size_t new_obj_idx : new_obj_idxs) {
            const ModelObject* new_object = plater.model().objects[new_obj_idx];
            for (size_t ii = 0; ii < new_object->instances.size(); ++ii)
                plates.notify_instance_update(static_cast<int>(new_obj_idx), static_cast<int>(ii), true);
        }
        if (ObjectList* object_list = app.obj_list())
            object_list->paste_objects_into_list(new_obj_idxs);
        plates.invalid_all_slice_result();
        plater.set_plater_dirty(true);
        return object_list_result(plater);
    }

    if (name == "object_transform") {
        const int obj_idx = object_index_0based(plater, args, "object");
        ModelObject& object = *plater.model().objects[static_cast<size_t>(obj_idx)];
        const bool has_position = args.contains("position_x_mm") || args.contains("position_y_mm");
        const bool has_rotate = args.contains("rotate_x_deg") || args.contains("rotate_y_deg") || args.contains("rotate_z_deg");
        const bool has_scale = args.contains("scale_percent");
        if (!has_position && !has_rotate && !has_scale)
            throw std::runtime_error("At least one of position, rotation or scale must be given");
        // Validate scale_percent before anything changes.
        if (has_scale) {
            const double percent = args.at("scale_percent").get<double>();
            if (percent < 1.0 || percent > 10000.0)
                throw std::runtime_error("scale_percent must be between 1 and 10000");
        }
        std::vector<int> targets;
        if (args.contains("instance")) {
            // MCP instance number is 1-based; ModelObject::instances is 0-based.
            targets.push_back(instance_index_0based(object, args, "instance"));
        } else {
            for (size_t ii = 0; ii < object.instances.size(); ++ii)
                targets.push_back(static_cast<int>(ii));
        }
        // Record whether the object was sinking BEFORE the transform: an intentionally sunk object
        // must stay sunk, while a non-sinking object is dropped back onto the bed afterwards so
        // scaling or rotation cannot push it under the bed.
        object.invalidate_bounding_box();
        const bool was_sinking = object.bounding_box().min.z() < -EPSILON;
        Plater::TakeSnapshot snapshot(&plater, "Transform Object");
        for (int inst_idx : targets)
            apply_instance_transform(plater, object, obj_idx, inst_idx, args);
        object.invalidate_bounding_box();
        if (was_sinking)
            // keep the sinking as-is, like Plater::changed_object's ensure_on_bed(true) does
            object.ensure_on_bed(true);
        else
            object.ensure_on_bed(false);
        auto& plates = plater.get_partplate_list();
        for (int inst_idx : targets)
            plates.notify_instance_update(obj_idx, inst_idx);
        // Drop to bed or keep the sinking, then refresh the 3D scene. changed_object takes a
        // 0-based object index; an off-by-one here would index out of bounds and crash, so
        // obj_idx is validated above.
        plater.changed_object(obj_idx);
        plates.invalid_all_slice_result();
        plater.set_plater_dirty(true);
        refresh_object_list(app);
        return object_list_result(plater);
    }

    if (name == "object_move_to_plate") {
        const int obj_idx = object_index_0based(plater, args, "object");
        const int plate_idx = plate_index_0based(plater, args, "plate");
        ModelObject& object = *plater.model().objects[static_cast<size_t>(obj_idx)];
        auto& plates = plater.get_partplate_list();
        Plater::TakeSnapshot snapshot(&plater, "Move Object to Plate");
        const Vec3d target_origin = plates.get_plate(plate_idx)->get_origin();
        for (size_t ii = 0; ii < object.instances.size(); ++ii) {
            ModelInstance* inst = object.instances[ii];
            const int from_plate = plates.find_instance(obj_idx, static_cast<int>(ii));
            if (from_plate >= 0 && from_plate != plate_idx) {
                // Keep the instance's position relative to its plate origin on the target plate.
                const Vec3d from_origin = plates.get_plate(from_plate)->get_origin();
                inst->set_offset(target_origin + (inst->get_offset() - from_origin));
                plates.get_plate(from_plate)->remove_instance(obj_idx, static_cast<int>(ii));
                plates.get_plate(plate_idx)->add_instance(obj_idx, static_cast<int>(ii), false);
            } else if (from_plate < 0) {
                // Standing on no plate (e.g. unprintable): move_position=true centers the instance
                // on the target plate so it is physically on the plate instead of outside it.
                plates.get_plate(plate_idx)->add_instance(obj_idx, static_cast<int>(ii), true);
            }
        }
        object.invalidate_bounding_box();
        plater.changed_object(obj_idx);
        plates.invalid_all_slice_result();
        plater.set_plater_dirty(true);
        plater.update();
        refresh_object_list(app);
        return object_list_result(plater);
    }

    if (name == "object_set_filament") {
        const int obj_idx = object_index_0based(plater, args, "object");
        const int slot = args.at("slot").get<int>();
        const size_t filament_count = bundle.filament_presets.size();
        if (slot < 1 || static_cast<size_t>(slot) > filament_count)
            throw std::runtime_error("slot must be between 1 and " + std::to_string(filament_count));
        ModelObject* object = plater.model().objects[static_cast<size_t>(obj_idx)];
        Plater::TakeSnapshot snapshot(&plater, "Change Filament");
        // Mirror the GUI "Change Filament" action (ObjectList::update_filament_in_config): set the
        // object's extruder option (1-based), then erase every volume's extruder override so the whole
        // object follows the new slot, and refresh the scene and the object list's filament column.
        object->config.set_key_value("extruder", new ConfigOptionInt(slot));
        for (ModelVolume* volume : object->volumes)
            if (volume->config.has("extruder"))
                volume->config.erase("extruder");
        plater.get_partplate_list().reset_thumbnail_assembly_view_data();
        plater.get_partplate_list().invalid_all_slice_result();
        plater.set_plater_dirty(true);
        plater.update();
        if (ObjectList* object_list = app.obj_list())
            object_list->sync_filament_from_model();
        return object_list_result(plater);
    }

    if (name == "part_set_filament") {
        const int obj_idx = object_index_0based(plater, args, "object");
        ModelObject* object = plater.model().objects[static_cast<size_t>(obj_idx)];
        // MCP part number is 1-based; ModelObject::volumes is 0-based.
        const int part_idx = part_index_0based(*object, args, "part");
        const int slot = args.at("slot").get<int>();
        const size_t filament_count = bundle.filament_presets.size();
        if (slot < 1 || static_cast<size_t>(slot) > filament_count)
            throw std::runtime_error("slot must be between 1 and " + std::to_string(filament_count));
        ModelVolume* volume = object->volumes[static_cast<size_t>(part_idx)];
        if (volume->type() != ModelVolumeType::MODEL_PART && volume->type() != ModelVolumeType::PARAMETER_MODIFIER)
            throw std::runtime_error(std::string("Part ") + std::to_string(part_idx + 1) + " is a " +
                                     part_type_name(volume->type()) + "; only model_part and modifier volumes can be assigned a filament");
        Plater::TakeSnapshot snapshot(&plater, "Change Filament");
        // Mirror ObjectList::set_extruder_for_selected_items for one volume item: set the volume's own
        // 1-based extruder option, refresh the ObjectList filament column, then refresh scene colors.
        if (volume->config.has("extruder"))
            volume->config.set("extruder", slot);
        else
            volume->config.set_key_value("extruder", new ConfigOptionInt(slot));
        plater.get_partplate_list().reset_thumbnail_assembly_view_data();
        plater.get_partplate_list().invalid_all_slice_result();
        plater.set_plater_dirty(true);
        plater.update();
        if (ObjectList* object_list = app.obj_list()) {
            object_list->sync_filament_from_model();
            plater.sidebar().update_incompatible_nozzle_notifications();
        }
        return object_list_result(plater);
    }

    if (name == "object_split_to_parts") {
        const int obj_idx = object_index_0based(plater, args, "object");
        ModelObject* object = plater.model().objects[static_cast<size_t>(obj_idx)];
        const size_t model_part_count = object->parts_count();
        if (model_part_count > 1)
            throw std::runtime_error("Object " + std::to_string(obj_idx + 1) +
                                     " already has more than one model part, so it cannot be split to parts");
        if (model_part_count == 0)
            throw std::runtime_error("Object " + std::to_string(obj_idx + 1) + " has no model part to split");
        size_t model_part_idx = 0;
        while (model_part_idx < object->volumes.size() && !object->volumes[model_part_idx]->is_model_part())
            ++model_part_idx;
        ModelVolume* volume = object->volumes[model_part_idx];
        const size_t body_count = its_number_of_patches(volume->mesh().its);
        if (body_count <= 1 || !volume->is_splittable())
            throw std::runtime_error("Object " + std::to_string(obj_idx + 1) +
                                     " has only one body, so it cannot be split");
        // Mirror ObjectList::split's non-modal path: the same printer-config extruder limit and world
        // scale determinant, then ModelVolume::split's underlying mesh operation.
        const auto* filament_colors = bundle.printers.get_edited_preset().config.option<ConfigOptionStrings>(
            "filament_colour", false);
        const unsigned int filament_count = filament_colors ? static_cast<unsigned int>(filament_colors->size()) : 1u;
        const auto world_transform = object->instances.empty() ?
                                     volume->get_matrix() :
                                     object->instances[0]->get_transformation().get_matrix() * volume->get_matrix();
        const float scale_det = std::fabs(world_transform.matrix().block(0, 0, 3, 3).determinant());
        // Dry-run ModelVolume::split's body computation so the snapshot is only taken when split()
        // will actually change the volume: split() bails out without modifying anything when the
        // split pieces are empty or do not match its ship map, which would leave a no-op snapshot.
        std::vector<std::unordered_map<int, int>> dry_ships;
        const std::vector<TriangleMesh> dry_meshes = volume->mesh().split_and_save_relationship(dry_ships, scale_det);
        if (dry_meshes.size() <= 1 || dry_meshes.size() != dry_ships.size())
            throw std::runtime_error("Object " + std::to_string(obj_idx + 1) +
                                     " has only one body, so it cannot be split");
        Plater::TakeSnapshot snapshot(&plater, "Split to parts");
        const size_t created = volume->split(filament_count, scale_det);
        if (created <= 1)
            throw std::runtime_error("Object " + std::to_string(obj_idx + 1) +
                                     " has only one body, so it cannot be split");
        object->input_file.clear();
        auto& plates = plater.get_partplate_list();
        plater.changed_object(obj_idx);
        plates.invalid_all_slice_result();
        plater.set_plater_dirty(true);
        plater.update();
        refresh_object_list(app);
        return object_list_result(plater);
    }

    if (name == "object_arrange") {
        const bool all_plates = args.value("all_plates", false);
        if (args.contains("plate")) {
            // MCP plate number is 1-based; Plater::select_plate takes a 0-based index. Select the named
            // plate first so it becomes the active plate, like the GUI does before arranging.
            const int index = plate_index_0based(plater, args, "plate");
            if (plater.select_plate(index) != 0)
                throw std::runtime_error("Bambu Studio could not select plate " + std::to_string(index + 1));
        }
        // ArrangeJob/OrientJob run on their own threads and track state with is_any_job_running; refuse
        // when one is already running so the job is not silently skipped or cancelled.
        if (plater.is_any_job_running())
            throw std::runtime_error("Bambu Studio is already running a plate job");
        // PREPARE_STATE_MENU arranges only the active plate; PREPARE_STATE_DEFAULT arranges all plates.
        plater.set_prepare_state(all_plates ? Job::PREPARE_STATE_DEFAULT : Job::PREPARE_STATE_MENU);
        plater.arrange();
        return {{"status", "started"}};
    }

    if (name == "object_auto_orient") {
        if (plater.is_any_job_running())
            throw std::runtime_error("Bambu Studio is already running a plate job");
        if (args.contains("object")) {
            const int obj_idx = object_index_0based(plater, args, "object");
            // Select the named object so the orient job orients it (prepare_selected orients the
            // selection); MCP object numbers are 1-based, Selection::add_object takes 0-based.
            GLCanvas3D* canvas = plater.get_view3D_canvas3D();
            if (canvas == nullptr)
                throw std::runtime_error("The 3D view is not available to select the object");
            Selection& selection = canvas->get_selection();
            selection.clear();
            selection.add_object(static_cast<unsigned int>(obj_idx), true);
            if (selection.is_empty())
                throw std::runtime_error("Bambu Studio could not select object " + std::to_string(obj_idx + 1));
            plater.set_prepare_state(Job::PREPARE_STATE_DEFAULT);
        } else {
            // No object given: orient every object on the active plate.
            plater.set_prepare_state(Job::PREPARE_STATE_MENU);
        }
        plater.orient();
        return {{"status", "started"}};
    }

    throw std::runtime_error("Unknown plate tool");
}

} // namespace Slic3r::GUI::Mcp
