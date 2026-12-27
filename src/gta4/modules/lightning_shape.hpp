#pragma once

/// Grows a natural lightning bolt around a rough guide line: fractal kinks on every scale and thin branches that fork
/// again and droop towards the ground. Depends on nothing but Vector, so it can run outside of the game.
namespace gta4::lightning_shape
{
	constexpr int LEVELS = 4; // the trunk, then up to three generations of branches

	struct strip_s
	{
		std::vector<Vector> points;
		float radius_start;
		float radius_end;
		int level;
	};

	class grower
	{
	public:
		/// @param distance from the camera to the bolt: far bolts get coarser kinks, and no strip gets thinner than a pixel
		std::vector<strip_s> grow(const std::vector<Vector>& guide, const float distance, const std::uint32_t seed)
		{
			m_state = seed | 1u;
			m_strips.clear();
			m_min_segment = std::max(5.0f, distance * 0.006f);
			m_pixel = distance * 0.0005f;

			float length = 0.0f;
			for (std::size_t i = 1u; i < guide.size(); i++) {
				length += (guide[i] - guide[i - 1u]).Length();
			}
			if (guide.size() < 2u || length < 1.0f) {
				return {};
			}

			// the guide's own zigzag is too regular: only its course is kept
			std::vector<Vector> course = { guide.front() };
			for (std::size_t i = 1u; i + 1u < guide.size(); i++)
			{
				if ((guide[i] - course.back()).Length() > length / 9.0f && (guide[i] - guide.back()).Length() > length / 18.0f) {
					course.push_back(guide[i]);
				}
			}
			course.push_back(guide.back());

			m_fall = course.back() - course.front();
			m_fall.Normalize();
			m_end = course.back().Dot(m_fall);
			add(course, length, 0);
			return std::move(m_strips);
		}

	private:
		float rand01()
		{
			m_state ^= m_state << 13; m_state ^= m_state >> 17; m_state ^= m_state << 5;
			return static_cast<float>(m_state >> 8) * (1.0f / 16777216.0f);
		}

		float rand11() { return rand01() * 2.0f - 1.0f; }

		/// random direction at a right angle to dir
		Vector sideways(const Vector& dir)
		{
			Vector side;
			do
			{
				const Vector r(rand11(), rand11(), rand11());
				side = r - dir * r.Dot(dir);
			} while (side.Length() < 0.1f);
			side.Normalize();
			return side;
		}

		void kink(const Vector& a, const Vector& b, std::vector<Vector>& out)
		{
			Vector dir = b - a;
			const float length = dir.Length();
			if (length < m_min_segment)
			{
				out.push_back(b);
				return;
			}
			dir.Normalize();
			const Vector mid = (a + b) * 0.5f + dir * (rand11() * 0.12f * length) + sideways(dir) * ((0.03f + 0.11f * rand01()) * length);
			kink(a, mid, out);
			kink(mid, b, out);
		}

		void add(const std::vector<Vector>& course, const float length, const int level)
		{
			constexpr float RADIUS[LEVELS] = { 1.5f, 0.6f, 0.35f, 0.2f };
			constexpr float PIXELS[LEVELS] = { 3.6f, 1.9f, 1.3f, 0.9f };

			strip_s strip;
			strip.level = level;
			strip.radius_start = std::max(RADIUS[level], PIXELS[level] * m_pixel);
			strip.radius_end = strip.radius_start * (level == 0 ? 0.9f : 0.45f);
			strip.points.push_back(course.front());
			for (std::size_t i = 1u; i < course.size(); i++) {
				kink(course[i - 1u], course[i], strip.points);
			}

			// nothing reaches further than the bolt itself, which ends at the ground
			for (std::size_t i = 1u; level > 0 && i < strip.points.size(); i++)
			{
				if (strip.points[i].Dot(m_fall) > m_end)
				{
					strip.points.resize(i);
					break;
				}
			}
			if (strip.points.size() < 2u) {
				return;
			}

			const auto points = strip.points; // the strips grow while branches are added
			m_strips.push_back(std::move(strip));
			if (level + 1 >= LEVELS || length < m_min_segment * 5.0f) {
				return;
			}

			const float interval = level == 0 ? length / 26.0f : length / 4.5f;
			float next = interval * (0.3f + rand01());
			float along = 0.0f;
			for (std::size_t i = 1u; i < points.size(); i++)
			{
				Vector dir = points[i] - points[i - 1u];
				const float step = dir.Length();
				along += step;
				if (along < next || along > length * 0.93f || step <= 0.0f) {
					continue;
				}
				next = along + interval * (0.3f + 1.4f * rand01());

				const float r = rand01();
				const float branch = level == 0
					? length * (0.06f + 0.42f * r * r) * (1.0f - 0.35f * along / length)
					: (length - along) * (0.3f + 0.5f * r);
				if (branch < m_min_segment * 2.0f) {
					continue;
				}

				dir.Normalize();
				dir = dir * 0.5f + m_fall * 0.5f;
				dir.Normalize();
				const float angle = 0.6f + 0.75f * rand01();
				grow_branch(points[i], dir * std::cos(angle) + sideways(dir) * std::sin(angle), branch, level + 1);
			}
		}

		void grow_branch(const Vector& start, Vector dir, const float length, const int level)
		{
			constexpr int PARTS = 6;
			std::vector<Vector> course = { start };
			for (auto i = 0; i < PARTS; i++)
			{
				dir.Normalize();
				course.push_back(course.back() + dir * (length / static_cast<float>(PARTS)));
				dir = dir + m_fall * 0.13f + sideways(dir) * (0.38f * rand01());
			}
			add(course, length, level);
		}

		std::uint32_t m_state = 1u;
		std::vector<strip_s> m_strips;
		Vector m_fall;
		float m_end = 0.0f;
		float m_min_segment = 0.0f;
		float m_pixel = 0.0f;
	};
}
