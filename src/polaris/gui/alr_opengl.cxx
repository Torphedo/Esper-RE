#include <glad/glad.h>
#include "alr_opengl.hxx"

#include <formats/alr.h>
#include <util/imgui_utils.hxx>
#include <alr/alr_file.hxx>
#include <alr/alr_dump.hxx>
#include <util/scope_timer.hxx>
#include <util/utils.hxx>

/* === Static index buffer implementation === */

const u16 gl_type_table[DATA_TYPE_COUNT] = {
    GL_BYTE, GL_UNSIGNED_BYTE,
    GL_SHORT, GL_UNSIGNED_SHORT,
    GL_INT, GL_UNSIGNED_INT,
    GL_FLOAT, GL_DOUBLE,
};

void edit_menu(vertex_attribute& attr) {
    const u8 min_components = 1;
    const u8 max_components = 4;
    ImGui::ScopedWidth width(20);

    ImGui::SliderScalar("# Components", ImGuiDataType_U8, &attr.components, &min_components, &max_components);
    ImGui::InputU16("Offset", &attr.offset);

    if (ImGui::BeginCombo("Data Type", nameof_type(attr.type))) {
        for (u32 i = 0; i < ARRAY_SIZE(data_type_names); i++) {
            // https://github.com/ocornut/imgui/issues/1658
            const bool selected = (attr.type == i);
            if (ImGui::Selectable(data_type_names[i])) {
                attr.type = data_type(i); // Update selection
            }
            if (selected) {
                // Focus on the selected entry
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    ImGui::Checkbox("Enable attribute", &attr.exists);
}

/* === Static vertex buffer implementation === */

bool vertex_buffer::setup() noexcept {
    if (initialized) {
        return true; // Don't setup twice and leak OpenGL objects
    }

    glGenVertexArrays(1, &vao);
    if (vao == 0) {
        return false;
    }

    glGenBuffers(1, &vbo);
    if (vbo == 0) {
        return false;
    }

    initialized = true;
    return true;
}

void vertex_buffer::destroy() noexcept {
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glDeleteVertexArrays(1, &vao);
    glDeleteBuffers(1, &vbo);
}

bool vertex_buffer::upload_vertex_buf(const u8* buf, u32 size) noexcept {
    if (!initialized) {
        return false;
    }

    buffer = (const void*)buf;
    buffer_size = size;
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, size, buf, GL_DYNAMIC_DRAW); 
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    return true;
}

bool vertex_buffer::apply_attributes() const noexcept {
    if (!initialized) {
        return false;
    }

    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);

    for (u32 i = 0; i < ARRAY_SIZE(attributes); i++) {
        const vertex_attribute attr = attributes[i];
        if (!attr.exists) {
            continue;
        }

        const u16 gl_type = gl_type_table[attr.type];

        // Update vertex format w/ OpenGL
        glEnableVertexAttribArray(i);
        glVertexAttribPointer(i, attr.components, gl_type, GL_FALSE, this->vertex_size, (void*)(u64)attr.offset);
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindVertexArray(0);
    
    return true;
}

void vertex_buffer::edit_menu() noexcept {
    const char* format_settings_help = "These may help if a model looks corrupted, or textures are applied wrong.";

    const bool format_settings = ImGui::CollapsingHeader("Vertex Format Settings");
    // Tooltip is placed on header, even if collapsed
    ImGui::SetItemTooltip(format_settings_help);

    if (format_settings) {
        ImGui::ScopedIndent indent(ImGui::CharWidth(2));
        ImGui::ScopedWidth width(20);

        ImGui::InputU16("Vertex size", &this->vertex_size);
        ImGui::InputU32("UV Divisor", &this->uv_divisor);

        // Edit menus per attribute
        if (ImGui::CollapsingHeader("Vertex Attributes")) {
            ImGui::ScopedIndent indent2(ImGui::CharWidth(2));
            if (ImGui::Button("Apply attribute changes")) {
                this->apply_attributes();
            }

            for (u32 i = 0; i < ARRAY_SIZE(attributes); i++) {
                // Give child window a unique name to avoid ImGui errors
                char label[32] = {0};
                snprintf(label, sizeof(label) - 1, "##%d", i);
                ImGui::Text("%s:", attribute_names[i]);
                ImGui::BeginChild(label, ImVec2(0, 0), ImGuiChildFlags_AutoResizeY);

                ::edit_menu(attributes[i]);

                ImGui::NewLine();
                ImGui::EndChild();
            }
        }
    }
}

void alr::mesh::render(texture_manager& tex_manager, alr::file& alr, render_context& ctx, const alr::mesh_instance& instance) const noexcept {
    if (!this->active) {
        return;
    }
    scope_timer overallTimer("renderActiveMeshes", true);

    const vertbuf_entry* vertbufs = chunks.vert_chunk->entries;
    const material_entry* materials = chunks.mat_chunk->entries;
    mat4s cam_xform = {};
    ctx.cam.proj_view((vec4*)cam_xform.raw);

    for (const index_buffer& idxbuf : idxbufs) {
        const idxbuf_header* header = (idxbuf_header*) (alr.data + idxbuf.idx_chunk_offset);
        const u32 idxbuf_size = sizeof(*header) + sizeof(*header->indices) * header->num_indices;

        const auto* pal = get_idxbuf_palette(alr.data, idxbuf.idx_chunk_offset);

        const mat4s xform = instance.transform(header->transform_idx);
        mat4s pvm = glms_mul(cam_xform, xform);
        if (!box_in_frustum(pvm, header->bounds.aabb_min, header->bounds.aabb_max)) {
            continue;
        }

        const vertex_buffer& gl_vertbuf = gl_vertbufs[header->vertex_buf];
        if (!idxbuf.active || !gl_vertbuf.active) {
            continue;
        }

        const vertbuf_entry& vertbuf = vertbufs[header->vertex_buf];
        const material_entry& material = materials[header->texture_idx];

        // Materials with these shaders have opaque textures that should be
        // added to the fragment color instead of overwriting it
        const char* additive_shaders[] = {
            "vkblink", "vklight", "vkwater3edge", "sc", "scal",
            "sbtscloud3", "svc",
        };

        // Encode all the shader names once on first run, to avoid re-encoding
        // every frame. This lets shader name comparisons just compare integers.
        static encoded_text encoded_additive_shaders[ARRAY_SIZE(additive_shaders)] = {};
        static bool doneEncoding = false;
        if (!doneEncoding) {
            for (u32 i = 0; i < ARRAY_SIZE(additive_shaders); i++) {
                const char* shader = additive_shaders[i];
                encoded_text& t = encoded_additive_shaders[i];
                t.text1 = encode_single32(shader);
                if (strlen(shader) > ENCODED_CHAR_COUNT) {
                    t.text2 = encode_single32(shader + ENCODED_CHAR_COUNT);
                }
            }
            doneEncoding = true;
        }


        bool useAdditive = false;
        {
            scope_timer compareTimer("renderCompareShaderNames", true);
            for (u32 i = 0; i < ARRAY_SIZE(additive_shaders); i++) {
                const encoded_text& t = encoded_additive_shaders[i];
                if (t.text1 != material.text1) {
                    continue;
                }
                if (t.text2 != material.text2) {
                    continue;
                }

                useAdditive = true;
                break;
            }
        }

        const u16 draw_mode = (header->primitive_type == IDX_TYPE_STRIP) ? GL_TRIANGLE_STRIP : GL_TRIANGLES;
        const u32 divisor = gl_vertbuf.uv_divisor;
        u32 normal_idx = material.normal_idx;
        u32 lightmap_idx = 0;
        if (material.vertbuf_format == ALR_VERTFMT_LBTS) {
            lightmap_idx = material.normal_idx;
            normal_idx = material.normal_backup_idx;
        }

        scope_timer glTimer("renderDoOpenGLCommands", true);
        if (ctx.render_skinning && material.vertbuf_format == ALR_VERTFMT_SWBOS) {
            ctx.set_shader(ctx.skinned_shader);

            mat4s paletteJoints[64] = {};
            for (u32 i = 0; i < MIN(pal->count, ARRAY_SIZE(paletteJoints)); i++) {
                const u8 idx = pal->joint_ids[i];
                if (idx < instance.skin_pose.size()) {
                    paletteJoints[i] = instance.skin_pose[idx];
                }
            }

            const float* data = (float*)paletteJoints;
            glUniformMatrix4fv(ctx.uniform_skin_xforms, pal->count, GL_FALSE, data);
            pvm = cam_xform;

        } else if (useAdditive) {
            ctx.set_shader(ctx.vkblink_shader);
        } else {
            ctx.set_shader(ctx.diffuse_shader);
        }

        const bool needWireframe = gl_vertbuf.wireframe || ctx.wireframe;
        if (needWireframe) {
            ctx.fbo.set_wireframe(true);
        }

        glBindVertexArray(gl_vertbuf.vao);
        glUniformMatrix4fv(ctx.uniform_pvm, 1, GL_FALSE, (float*)pvm.raw);
        glUniform1ui(ctx.uniform_uv_divisor, divisor);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex_manager.get(alr, material.texture_idx));

        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, tex_manager.get(alr, normal_idx));

        if (lightmap_idx) {
            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_2D, tex_manager.get(alr, lightmap_idx));
        }

        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, idxbuf.obj);
        glDrawElements(draw_mode, header->num_indices, GL_UNSIGNED_SHORT, 0);

        if (needWireframe) {
            ctx.fbo.set_wireframe(false);
        }

        if (lightmap_idx) {
            // Make sure lightmap samples all zeroes
            glBindTexture(GL_TEXTURE_2D, 0);
        }
    }

    if (ctx.show_bounding_boxes) {
        ctx.set_shader(ctx.cube_shader);
        glBindVertexArray(ctx.blank_vao);
        ctx.fbo.set_wireframe(true);
        for (const index_buffer& idxbuf : idxbufs) {
            const idxbuf_header *header = (idxbuf_header *) (alr.data + idxbuf.idx_chunk_offset);
            const mat4s xform = instance.transform(header->transform_idx);

            const vec3s center = glms_vec3_make((float*)&header->bounds.center);
            const vec3s max = glms_vec3_make((float*)&header->bounds.aabb_max);
            const vec3s min = glms_vec3_make((float*)&header->bounds.aabb_min);
            const mat4s scale = glms_scale_make(glms_vec3_abs(glms_vec3_sub(max, center)));
            const mat4s box_xform = glms_mul(glms_translate_make(center), scale);

            const mat4s pvm = glms_mul(cam_xform, glms_mul(xform, box_xform));

            glUniformMatrix4fv(ctx.uniform_pvm, 1, GL_FALSE, (float*)pvm.raw);
            glDrawArrays(GL_LINES, 0, 24);
        }
        ctx.fbo.set_wireframe(false);
    }

    glBindTexture(GL_TEXTURE_2D, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glBindVertexArray(0);
}

void alr::mesh::destroy() noexcept {
    for (auto& idxbuf : idxbufs) {
        glDeleteBuffers(1, &idxbuf.obj);
    }

    for (vertex_buffer& vertbuf : gl_vertbufs) {
        vertbuf.destroy();
    }
}

alr::mesh load_alr_mesh(const alr::file& alr, u32 idx) {
    alr::mesh out = {};
    alr_model_desc model = alr.model_at_idx(idx);
    out.chunks = model;

    if (!model.vert_chunk) {
        LOG_MSG(error, "Failed to load static mesh!\n");
        return out;
    }

    // Get the actual vertex buffer
    const u8* resbuf = alr.resource_buffer();

    for (u32 i = 0; i < model.vert_chunk->num_entries; i++) {
        vertex_buffer vertbuf = {};
        const vertbuf_entry& entry = model.vert_chunk->entries[i];
        const u8* vertices = resbuf + entry.data_ptr;

        // Upload vertex buffer
        vertbuf.setup();
        vertbuf.upload_vertex_buf(vertices, entry.vertex_size * entry.vertex_count);
        get_vert_attribute(&vertbuf, entry);
        vertbuf.apply_attributes();
        out.gl_vertbufs.push_back(vertbuf);
    }

    // We need offsets for the index buffer object
    const ptrdiff_t idx_chunk_offset = (ptrdiff_t)model.idx_chunk - (ptrdiff_t)alr.data;
    vfile vf = vfile_open(alr.data, alr.alr_size);
    vfile_seek(&vf, idx_chunk_offset);

    // Parse all index buffers
    auto* chunk = (chunk_generic*)vfile_cur(vf);
    while (chunk->id != ALR_ID_END_INDICES) {
        const idxbuf_header* idx_header = (idxbuf_header*)vfile_cur(vf);
        if (chunk->id == 0x2) {
            index_buffer idxbuf(vf.pos);
            glGenBuffers(1, &idxbuf.obj);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, idxbuf.obj);
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, idx_header->num_indices * sizeof(u16), idx_header->indices, GL_DYNAMIC_DRAW);

            const vertbuf_entry* entries = model.vert_chunk->entries;
            if (entries[idx_header->vertex_buf].vertex_size == 12) {
                // This only has space for position, it'll be a solid color and look
                // ugly in the viewport.
                out.gl_vertbufs[idx_header->vertex_buf].active = false;
            }

            out.idxbufs.push_back(idxbuf);
        }

        // Prepare to read next index buffer
        vfile_seek(&vf, chunk->size);
        chunk = (chunk_generic*)vfile_cur(vf);
        assert(chunk->id < 0x15);
    }
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

    // Calculate bind pose matrices
    const u32 joint_count = model.skel_chunk->joint_count;
    out.bind_pose.reserve(joint_count);
    for (u32 i = 0; i < model.skel_chunk->joint_count; i++) {
        const mat4s xform = alr::joint_bind_xform(model.skel_chunk, i);
        out.bind_pose.push_back(xform);
    }

    return out;
}

/* === Mesh instance implementation === */

float alr::mesh_instance::raycast(const void* alr_data, ray_t ray, u32& vertbufIdxOut) const noexcept {
    float bestDistance = INFINITY;
    for (const index_buffer& idxbuf : mesh.idxbufs) {
        const idxbuf_header* header = idxbuf.original_data(alr_data);
        const vertex_buffer& v = mesh.gl_vertbufs[header->vertex_buf];
        if (!v.active || !idxbuf.active) {
            continue;
        }

        // (Possibly animated) transform
        mat4s xform = transform(header->transform_idx);
        float dist = ::raycast(ray, v.buffer, v.vertex_size, xform, header);
        if (dist < bestDistance) {
            bestDistance = dist;
            vertbufIdxOut = header->vertex_buf;
        }
    }

    return bestDistance;
}

mat4s alr::mesh_instance::transform(u32 joint_idx) const noexcept {
    scope_timer compareTimer("renderCalcMeshTransform", true);
    if (pos && rot) {
        mat4s rot_xform = glms_euler_zyx(*rot);
        mat4s pos_xform = glms_translate(GLMS_MAT4_IDENTITY_INIT, *pos);
        return glms_mat4_mul(pos_xform, rot_xform);
    }

    if (joint_idx < anim_pose.size()) {
        return anim_pose[joint_idx];
    }
    return glms_mat4_identity();
}

void alr::mesh_instance::update_animation(const alr::file& alr, u32 anim_id, float delta_time) noexcept {
    scope_timer timer("renderCalcAnimation", true);
    const chunk_armature* skel = mesh.chunks.skel_chunk;
    if (!skel) {
        return;
    }
    anim_pose.resize(skel->joint_count);

    anim_frame += delta_time / ANIMATION_FRAMETIME;
    for (u32 i{}; i < skel->joint_count; i++) {
        anim_pose[i] = alr.joint_final_xform(skel, anim_id, i, anim_frame);
    }
}

void alr::mesh_instance::update_skinning(const alr::file& alr, u32 anim_id, float delta_time) noexcept {
    scope_timer timer("renderCalcSkinning", true);
    const chunk_armature* skel = mesh.chunks.skel_chunk;
    if (!skel) {
        return;
    }
    skin_pose.clear();

    // The skinning matrix transforms a vertex from the bind pose to the
    // animated pose. The animation pose transform goes from the origin to the
    // bone's animated position.
    // In a skinned mesh, the vertices are already in the bind pose (T-pose),
    // not the origin. So, we invert the bind pose to make their coordinates
    // relative to the bone (aka. skin space) before applying the animation pose.
    for (u32 i{}; i < skel->joint_count; i++) {
        const mat4s inv_bind = glms_mat4_inv(mesh.bind_pose[i]);
        const mat4s skin = glms_mat4_mul(anim_pose[i], inv_bind);
        skin_pose.push_back(skin);
    }
}

void alr::mesh_instance::render(texture_manager& tex_manager, alr::file& alr, render_context& ctx) const noexcept {
    mesh.render(tex_manager, alr, ctx, *this);
}

alr::mesh_instance::mesh_instance(const alr::mesh& mesh, vec3s* pos, vec3s* rot)
    : mesh(mesh), pos(pos), rot(rot)
{
    return;
}

void get_vert_attribute(vertex_buffer* out, vertbuf_entry vert_header) {
    // Search our table of known formats
    vertex_format_t format = format_by_id(vert_header.format);

    // Copy format data to the output
    out->vertex_size = format.size;
    // TODO: Make divisors per-attribute instead of UV-only
    out->uv_divisor = format.attributes[ATTRIBUTE_TEXCOORD].divisor;
    memcpy(out->attributes, format.attributes, sizeof(format.attributes));
}

