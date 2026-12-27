#include "std_include.hpp"
#include "lightning_bolts.hpp"

#include "comp_settings.hpp"
#include "lightning_shape.hpp"
#include "renderer.hpp"
#include "renderer_api.hpp"

namespace gta4
{
	namespace
	{
		using namespace remix_draw_state;

		DETOUR_TYPEDEF(ScriptDrawCorona, void, __cdecl, float x, float y, float z, float size, int type, int flare, int r, int g, int b);

		// the mod's bolts are ~6000 in size and shrink while they fade, every other script corona stays far below this
		constexpr float MIN_BOLT_SIZE = 100.0f;
		constexpr float FULL_BOLT_SIZE = 6000.0f;
		constexpr std::size_t MAX_POINTS = 4096u;

		struct point_s
		{
			Vector pos;
			float size;
			std::uint32_t color;
		};

		// the thinner a branch, the less it glows and the bluer it looks
		constexpr float LEVEL_GLOW[lightning_shape::LEVELS] = { 1.0f, 0.3f, 0.12f, 0.05f };
		constexpr float BRANCH_TINT[3] = { 0.45f, 0.68f, 1.0f };

		struct bolt_s
		{
			remixapi_MeshHandle mesh = nullptr;
			std::string path; // for the runtime, see send_flash
			float distance = 0.0f;
			float brightness = 0.0f;
			bool visible = false;
		};

		std::mutex g_mutex;
		std::vector<point_s> g_collecting; // game thread only
		std::vector<point_s> g_published;  // guarded by g_mutex
		std::uint32_t g_published_at = 0u; // guarded by g_mutex

		std::unordered_map<std::uint64_t, bolt_s> g_bolts; // a bolt keeps its shape for as long as it is visible
		remixapi_MaterialHandle g_materials[lightning_shape::LEVELS] = {};
		std::uint32_t g_material_color = 0u;
		std::string g_sent_path;
		bool g_flash_sent = false;

		void __cdecl ScriptDrawCorona_hk(float x, float y, float z, float size, int type, int flare, int r, int g, int b)
		{
			if (size >= MIN_BOLT_SIZE && std::isfinite(x + y + z + size) && g_collecting.size() < MAX_POINTS)
			{
				const auto channel = [](const int v) { return static_cast<std::uint32_t>(std::clamp(v, 0, 255)); };
				g_collecting.push_back({ Vector(x, y, z), size, (channel(r) << 16) | (channel(g) << 8) | channel(b) });
			}
			ScriptDrawCorona_og(x, y, z, size, type, flare, r, g, b);
		}

		void destroy_bolts(const bool only_invisible)
		{
			std::erase_if(g_bolts, [&](const auto& entry)
			{
				if (only_invisible && entry.second.visible) {
					return false;
				}
				if (entry.second.mesh) {
					shared::common::remix_api::get().m_bridge.DestroyMesh(entry.second.mesh);
				}
				return true;
			});
		}

		bool update_materials(const std::uint32_t color)
		{
			const auto& bridge = shared::common::remix_api::get().m_bridge;
			if (g_materials[0] && g_material_color == color) {
				return true;
			}

			destroy_bolts(false);
			for (auto level = 0; level < lightning_shape::LEVELS; level++)
			{
				if (g_materials[level])
				{
					bridge.DestroyMaterial(g_materials[level]);
					g_materials[level] = nullptr;
				}

				const auto channel = [&](const int c)
				{
					return static_cast<float>((color >> (16 - 8 * c)) & 0xFFu) / 255.0f * (level > 0 ? BRANCH_TINT[c] : 1.0f);
				};

				remixapi_MaterialInfoOpaqueEXT opaque = {};
				opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
				opaque.roughnessTexture = L"";
				opaque.metallicTexture = L"";
				opaque.heightTexture = L"";
				opaque.opacityConstant = 1.0f;
				opaque.roughnessConstant = 1.0f;
				opaque.alphaTestType = static_cast<int>(VK_COMPARE_ALWAYS);

				remixapi_MaterialInfo info = {};
				info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
				info.pNext = &opaque;
				info.hash = shared::utils::string_hash64(std::format("api_lightning_bolt_material{}", level)) ^ color;
				info.albedoTexture = L"";
				info.normalTexture = L"";
				info.tangentTexture = L"";
				info.emissiveTexture = L"";
				info.emissiveIntensity = LEVEL_GLOW[level]; // scaled per frame by the instance
				info.emissiveColorConstant = { channel(0), channel(1), channel(2) };
				info.filterMode = 1;
				info.wrapModeU = 1;
				info.wrapModeV = 1;

				if (bridge.CreateMaterial(&info, &g_materials[level]) != REMIXAPI_ERROR_CODE_SUCCESS || !g_materials[level])
				{
					g_materials[0] = nullptr; // try again next frame
					return false;
				}
			}
			g_material_color = color;
			return true;
		}

		/// a tube along the strip, thinner towards its end
		void add_tube(const lightning_shape::strip_s& strip, const float width,
			std::vector<remixapi_HardcodedVertex>& vertices, std::vector<std::uint32_t>& indices)
		{
			const auto& points = strip.points;
			const std::uint32_t sides = strip.level == 0 ? 5u : 3u;
			Vector side(1.0f, 0.0f, 0.0f);
			for (std::size_t i = 0u; i < points.size(); i++)
			{
				const auto& p = points[i];
				Vector dir = points[std::min(i + 1u, points.size() - 1u)] - points[i > 0u ? i - 1u : 0u];
				dir.Normalize();

				// carried along the bolt, so the tube does not twist
				side = side - dir * side.Dot(dir);
				if (side.Length() < 0.1f) {
					side = std::abs(dir.z) < 0.9f ? dir.Cross(Vector(0.0f, 0.0f, 1.0f)) : dir.Cross(Vector(0.0f, 1.0f, 0.0f));
				}
				side.Normalize();
				const Vector up = dir.Cross(side);

				const float along = static_cast<float>(i) / static_cast<float>(points.size() - 1u);
				const float radius = width * std::lerp(strip.radius_start, strip.radius_end, along);

				const auto base = static_cast<std::uint32_t>(vertices.size());
				for (auto s = 0u; s < sides; s++)
				{
					const float angle = static_cast<float>(s) * (6.2831853f / static_cast<float>(sides));
					const Vector normal = side * std::cos(angle) + up * std::sin(angle);
					remixapi_HardcodedVertex v = {};
					for (auto c = 0; c < 3; c++)
					{
						v.position[c] = p[c] + normal[c] * radius;
						v.normal[c] = normal[c];
					}
					v.color = 0xFFFFFFFFu;
					vertices.push_back(v);

					if (i + 1u < points.size())
					{
						const auto next = (s + 1u) % sides;
						indices.insert(indices.end(), { base + s, base + next, base + s + sides, base + next, base + next + sides, base + s + sides });
					}
				}
			}
		}

		bolt_s create_bolt(const std::vector<Vector>& guide, const Vector& eye, const std::uint64_t key, const float width)
		{
			bolt_s bolt;
			bolt.distance = FLT_MAX;
			for (const auto& p : guide) {
				bolt.distance = std::min(bolt.distance, (p - eye).Length());
			}

			const auto strips = lightning_shape::grower().grow(guide, bolt.distance, static_cast<std::uint32_t>(key ^ (key >> 32)));
			if (strips.empty()) {
				return bolt;
			}

			std::vector<remixapi_HardcodedVertex> vertices[lightning_shape::LEVELS];
			std::vector<std::uint32_t> indices[lightning_shape::LEVELS];
			for (const auto& strip : strips) {
				add_tube(strip, width, vertices[strip.level], indices[strip.level]);
			}

			std::vector<remixapi_MeshInfoSurfaceTriangles> surfaces;
			for (auto level = 0; level < lightning_shape::LEVELS; level++)
			{
				if (indices[level].empty()) {
					continue;
				}
				remixapi_MeshInfoSurfaceTriangles triangles = {};
				triangles.vertices_values = vertices[level].data();
				triangles.vertices_count = static_cast<std::uint32_t>(vertices[level].size());
				triangles.indices_values = indices[level].data();
				triangles.indices_count = static_cast<std::uint32_t>(indices[level].size());
				triangles.material = g_materials[level];
				surfaces.push_back(triangles);
			}

			remixapi_MeshInfo mesh_info = {};
			mesh_info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
			mesh_info.hash = shared::utils::string_hash64("api_lightning_bolt_mesh") ^ key;
			mesh_info.surfaces_values = surfaces.data();
			mesh_info.surfaces_count = static_cast<std::uint32_t>(surfaces.size());
			if (shared::common::remix_api::get().m_bridge.CreateMesh(&mesh_info, &bolt.mesh) != REMIXAPI_ERROR_CODE_SUCCESS) {
				bolt.mesh = nullptr;
			}

			constexpr std::size_t PATH_POINTS = 8u; // LIGHTNING_PATH_POINTS of the runtime
			const auto& trunk = strips.front().points;
			for (std::size_t i = 0u; i < PATH_POINTS; i++)
			{
				const auto& p = trunk[i * (trunk.size() - 1u) / (PATH_POINTS - 1u)];
				bolt.path += std::format("{:.1f} {:.1f} {:.1f} ", p.x, p.y, p.z);
			}
			return bolt;
		}

		/// the runtime lights the clouds, the air and the city from the bolt (options of our dxvk-remix build, unknown elsewhere)
		void send_flash(const std::string& path, const float strength)
		{
			const auto& bridge = shared::common::remix_api::get().m_bridge;
			if (!bridge.SetConfigVariable || (strength <= 0.0f && !g_flash_sent)) {
				return;
			}

			if (strength > 0.0f && path != g_sent_path)
			{
				bridge.SetConfigVariable("rtx.atmosphere.lightningExternalPath", path.c_str());
				g_sent_path = path;
			}
			bridge.SetConfigVariable("rtx.atmosphere.lightningExternalStrength", std::format("{:.3f}", strength).c_str());
			g_flash_sent = strength > 0.0f;
		}
	}

	void lightning_bolts::on_game_frame()
	{
		std::lock_guard lock(g_mutex);
		g_published.swap(g_collecting);
		g_published_at = GetTickCount();
		g_collecting.clear();
	}

	void lightning_bolts::render()
	{
		static const auto gs = comp_settings::get();
		static std::vector<point_s> points;

		{
			std::lock_guard lock(g_mutex);
			points = g_published;
			if (GetTickCount() - g_published_at > 250u) {
				points.clear(); // the game thread is stalled
			}
		}

		const auto viewport = game::pCurrentViewport;
		if (points.empty() || !gs->api_lightning_bolts_enabled._bool() || !renderer_api::is_runtime_supported() || !viewport || !viewport->wp
			|| !update_materials(points[0].color))
		{
			destroy_bolts(false);
			send_flash({}, 0.0f);
			return;
		}

		const auto& cam = viewport->wp->cameraInv;
		const Vector eye(cam.m[3][0], cam.m[3][1], cam.m[3][2]);

		for (auto& [key, bolt] : g_bolts) {
			bolt.visible = false;
		}

		// the points of a strip follow each other and their spacing grows slowly, a larger jump is the next strip
		std::size_t first = 0u;
		float spacing = 0.0f;
		for (std::size_t i = 1u; i <= points.size(); i++)
		{
			const float step = i < points.size() ? (points[i].pos - points[i - 1u].pos).Length() : 0.0f;
			if (i < points.size() && step < 30.0f + 2.5f * spacing && points[i].size == points[first].size)
			{
				spacing = step;
				continue;
			}

			// strips that start on an earlier one are the mod's own branches, ours replace them
			const bool is_branch = std::any_of(points.begin(), points.begin() + static_cast<std::ptrdiff_t>(first),
				[&](const point_s& p) { return (p.pos - points[first].pos).Length() < 60.0f; });
			if (i - first >= 2u && !is_branch)
			{
				const auto& start = points[first].pos;
				const auto key = shared::utils::string_hash64(std::format("{:.1f} {:.1f} {:.1f}", start.x, start.y, start.z));
				auto it = g_bolts.find(key);
				if (it == g_bolts.end())
				{
					std::vector<Vector> guide;
					for (auto p = first; p < i; p++) {
						guide.push_back(points[p].pos);
					}
					it = g_bolts.emplace(key, create_bolt(guide, eye, key, gs->api_lightning_bolts_width.get_as<float>())).first;
				}
				it->second.visible = true;
				it->second.brightness = std::min(points[first].size / FULL_BOLT_SIZE, 1.0f);
			}
			first = i;
			spacing = 0.0f;
		}
		destroy_bolts(true);

		const auto& bridge = shared::common::remix_api::get().m_bridge;
		const bolt_s* nearest = nullptr;
		renderer_api::submit_camera();
		for (const auto& [key, bolt] : g_bolts)
		{
			if (!bolt.mesh) {
				continue;
			}
			if (!nearest || bolt.distance < nearest->distance) {
				nearest = &bolt;
			}

			remixapi_InstanceInfoD3DOverridesEXT overrides = {};
			overrides.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_D3D_OVERRIDES_EXT;
			overrides.modifierFlags = static_cast<std::uint32_t>(RemixModifier::EmissiveScalar);
			overrides.emissiveScale = std::max(gs->api_lightning_bolts_emissive_scale.get_as<float>(), 0.0f) * bolt.brightness;

			remixapi_InstanceInfo instance = {};
			instance.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
			instance.pNext = &overrides;
			instance.mesh = bolt.mesh;
			instance.transform.matrix[0][0] = 1.0f;
			instance.transform.matrix[1][1] = 1.0f;
			instance.transform.matrix[2][2] = 1.0f;
			instance.doubleSided = TRUE;
			bridge.DrawInstance(&instance);
		}
		send_flash(nearest ? nearest->path : g_sent_path, nearest ? nearest->brightness : 0.0f);
	}

	lightning_bolts::lightning_bolts()
	{
		if (!game::func_addr__ScriptDrawCorona)
		{
			shared::common::log("LightningBolts", "Missing game address, module disabled.", shared::common::LOG_TYPE::LOG_TYPE_ERROR, true);
			return;
		}

		shared::utils::hook::detour(game::func_addr__ScriptDrawCorona, &ScriptDrawCorona_hk, DETOUR_CAST(ScriptDrawCorona_og));
		shared::common::log("LightningBolts", "Module initialized.", shared::common::LOG_TYPE::LOG_TYPE_DEFAULT, false);
	}
}
