#pragma once

namespace gta4
{
	/// Lightning bolts of script mods (Project Thunder CE). They draw a bolt as a row of huge coronas with the DRAW_CORONA
	/// native, which ends in the corona registration this mod disables (lamp glow). The rows are drawn as glowing tubes
	/// through the Remix API instead, and the runtime's cloud flash follows the bolt.
	class lightning_bolts final : public shared::common::loader::component_module
	{
	public:
		lightning_bolts();

		/// game thread, once per frame: hands the coronas of the last frame to the render thread
		static void on_game_frame();

		/// render thread, once per frame before the runtime's injection
		static void render();
	};
}
