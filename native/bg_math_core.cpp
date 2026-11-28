#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <limits>
#include <memory>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace py = pybind11;

// ============================================================================
// 0. DATA STRUCTURES, ZERO-COPY BUFFER VIEW, AND CACHE-FRIENDLY KD-TREE
// ============================================================================

struct MeshMetrics {
    double elongation = 1.0;
    double symmetry_score = 0.0;
    std::vector<double> dimensions = {0.0, 0.0, 0.0};
    std::vector<double> center = {0.0, 0.0, 0.0};
};

// Accepts contiguous 1D float64 buffer-protocol objects (array.array('d'),
// memoryview, numpy.ndarray) with zero copy, and falls back seamlessly to
// Python list/tuple sequences for full backward compatibility.
// Must be constructed and destroyed while the Python GIL is held.
struct DoubleBufferView {
    const double* data = nullptr;
    size_t size = 0;

    explicit DoubleBufferView(const py::object& obj) {
        if (py::isinstance<py::buffer>(obj)) {
            py::buffer buf = py::reinterpret_borrow<py::buffer>(obj);
            py::buffer_info info = buf.request();
            if (info.ndim == 1 && info.itemsize == static_cast<py::ssize_t>(sizeof(double)) &&
                (info.format == "d" || info.format == "=d" || info.format == "<d") &&
                (info.size == 0 || info.strides[0] == static_cast<py::ssize_t>(sizeof(double)))) {
                buffer_info_ = std::move(info);
                has_buffer_ = true;
                data = static_cast<const double*>(buffer_info_.ptr);
                size = static_cast<size_t>(buffer_info_.size);
                return;
            }
        }
        owned_ = py::cast<std::vector<double>>(obj);
        data = owned_.empty() ? nullptr : owned_.data();
        size = owned_.size();
    }

    DoubleBufferView(const DoubleBufferView&) = delete;
    DoubleBufferView& operator=(const DoubleBufferView&) = delete;

    bool empty() const noexcept { return size == 0; }

private:
    py::buffer_info buffer_info_;
    bool has_buffer_ = false;
    std::vector<double> owned_;
};

struct PosHash {
    size_t operator()(const std::tuple<long long, long long, long long>& v) const noexcept {
        uint64_t h = static_cast<uint64_t>(std::get<0>(v)) * 0x9E3779B97F4A7C15ULL;
        h ^= static_cast<uint64_t>(std::get<1>(v)) * 0xBF58476D1CE4E5B9ULL +
             0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
        h ^= static_cast<uint64_t>(std::get<2>(v)) * 0x94D049BB133111EBULL +
             0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
        h ^= (h >> 30);
        h *= 0xBF58476D1CE4E5B9ULL;
        h ^= (h >> 27);
        return static_cast<size_t>(h);
    }
};

struct KDNode {
    double x;
    double y;
    double z;
    int left;
    int right;
    unsigned char axis;
};

class KDTree {
public:
    KDTree(const double* points, size_t value_count) : root_(-1) {
        if (!points || value_count < 3) return;
        const size_t count = value_count / 3;
        std::vector<std::array<double, 3>> finite_points;
        finite_points.reserve(count);
        for (size_t index = 0; index < count; ++index) {
            const double x = points[index * 3];
            const double y = points[index * 3 + 1];
            const double z = points[index * 3 + 2];
            if (std::isfinite(x) && std::isfinite(y) && std::isfinite(z)) {
                finite_points.push_back({{x, y, z}});
            }
        }
        nodes_.reserve(finite_points.size());
        root_ = build(finite_points, 0, finite_points.size());
    }

    explicit KDTree(const std::vector<double>& points)
        : KDTree(points.data(), points.size()) {}

    bool empty() const noexcept { return root_ < 0; }
    size_t point_count() const noexcept { return nodes_.size(); }

    double nearest_sq(double x, double y, double z) const noexcept {
        return nearest_sq_bounded(x, y, z, std::numeric_limits<double>::max());
    }

    double nearest_sq_bounded(double x, double y, double z, double best) const noexcept {
        if (root_ < 0 || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
            return best;
        }
        int node_stack[64];
        double bound_stack[64];
        int sp = 0;
        int current = root_;

        while (true) {
            while (current >= 0) {
                const KDNode& node = nodes_[static_cast<size_t>(current)];
                const double dx = x - node.x;
                const double dy = y - node.y;
                const double dz = z - node.z;
                const double distance_sq = dx * dx + dy * dy + dz * dz;
                if (distance_sq < best) {
                    best = distance_sq;
                    if (best == 0.0) return 0.0;
                }

                const double delta = (node.axis == 0) ? dx : ((node.axis == 1) ? dy : dz);
                const int near_node = (delta <= 0.0) ? node.left : node.right;
                const int far_node = (delta <= 0.0) ? node.right : node.left;

                const double delta_sq = delta * delta;
                if (far_node >= 0 && delta_sq <= best && sp < 64) {
                    node_stack[sp] = far_node;
                    bound_stack[sp] = delta_sq;
                    ++sp;
                }
                current = near_node;
            }

            current = -1;
            while (sp > 0) {
                --sp;
                if (bound_stack[sp] <= best) {
                    current = node_stack[sp];
                    break;
                }
            }
            if (current < 0) break;
        }
        return best;
    }

private:
    std::vector<KDNode> nodes_;
    int root_;

    int build(std::vector<std::array<double, 3>>& pts, size_t begin, size_t end) {
        if (begin >= end) return -1;

        // Split along the axis with the largest bounding span to avoid
        // degenerate trees on thin/elongated geometry (pipes, wires, plates).
        double min_v[3] = {pts[begin][0], pts[begin][1], pts[begin][2]};
        double max_v[3] = {pts[begin][0], pts[begin][1], pts[begin][2]};
        for (size_t i = begin + 1; i < end; ++i) {
            for (int a = 0; a < 3; ++a) {
                if (pts[i][a] < min_v[a]) min_v[a] = pts[i][a];
                if (pts[i][a] > max_v[a]) max_v[a] = pts[i][a];
            }
        }
        int axis = 0;
        double span0 = max_v[0] - min_v[0];
        double span1 = max_v[1] - min_v[1];
        double span2 = max_v[2] - min_v[2];
        if (span1 > span0) {
            axis = 1;
            span0 = span1;
        }
        if (span2 > span0) {
            axis = 2;
        }

        const size_t middle = begin + (end - begin) / 2;
        std::nth_element(
            pts.begin() + static_cast<std::ptrdiff_t>(begin),
            pts.begin() + static_cast<std::ptrdiff_t>(middle),
            pts.begin() + static_cast<std::ptrdiff_t>(end),
            [axis](const std::array<double, 3>& left, const std::array<double, 3>& right) {
                return left[static_cast<size_t>(axis)] < right[static_cast<size_t>(axis)];
            }
        );

        const int node_index = static_cast<int>(nodes_.size());
        const auto& mid = pts[middle];
        nodes_.push_back({mid[0], mid[1], mid[2], -1, -1, static_cast<unsigned char>(axis)});
        const int left = build(pts, begin, middle);
        const int right = build(pts, middle + 1, end);
        nodes_[static_cast<size_t>(node_index)].left = left;
        nodes_[static_cast<size_t>(node_index)].right = right;
        return node_index;
    }
};

// Only spawn OS threads when the estimated workload clearly exceeds Windows
// thread creation overhead; avoids thread-pool DLL teardown deadlocks.
static unsigned int adaptive_thread_count(size_t outer_count, size_t estimated_work) {
    if (outer_count < 512 || estimated_work < 250000) return 1;
    unsigned int hardware = std::thread::hardware_concurrency();
    if (hardware == 0) hardware = 4;
    return static_cast<unsigned int>(std::max<size_t>(
        1, std::min<size_t>(16, std::min<size_t>(hardware, outer_count))));
}

// ============================================================================
// 1. DISTANCE & COVERAGE ANALYSIS (MULTI-THREADED, ZERO-COPY BUFFER READY)
// ============================================================================

static double calculate_avg_distance_with_tree(
    const double* lp_data,
    size_t lp_size,
    const KDTree& hp_tree)
{
    const size_t lp_count = lp_size / 3;
    if (!lp_data || lp_count == 0 || lp_size % 3 != 0 || hp_tree.empty()) {
        return std::numeric_limits<double>::max();
    }

    const unsigned int num_threads = adaptive_thread_count(lp_count, lp_count * 16);
    std::vector<double> thread_sums(num_threads, 0.0);
    std::vector<size_t> thread_counts(num_threads, 0);

    auto worker = [&](unsigned int thread_id) {
        const size_t start = (lp_count * thread_id) / num_threads;
        const size_t end = (lp_count * (thread_id + 1)) / num_threads;
        double sum = 0.0;
        size_t valid_count = 0;
        for (size_t index = start; index < end; ++index) {
            const double x = lp_data[index * 3];
            const double y = lp_data[index * 3 + 1];
            const double z = lp_data[index * 3 + 2];
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) continue;
            const double nearest = hp_tree.nearest_sq(x, y, z);
            if (std::isfinite(nearest) && nearest < std::numeric_limits<double>::max()) {
                sum += std::sqrt(nearest);
                ++valid_count;
            }
        }
        thread_sums[thread_id] = sum;
        thread_counts[thread_id] = valid_count;
    };

    if (num_threads == 1) {
        worker(0);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(num_threads);
        for (unsigned int index = 0; index < num_threads; ++index) threads.emplace_back(worker, index);
        for (auto& thread : threads) thread.join();
    }

    double total_sum = 0.0;
    size_t total_count = 0;
    for (unsigned int index = 0; index < num_threads; ++index) {
        total_sum += thread_sums[index];
        total_count += thread_counts[index];
    }
    return total_count ? total_sum / static_cast<double>(total_count) : std::numeric_limits<double>::max();
}

static double calculate_min_distance_with_tree(
    const double* source_data,
    size_t source_size,
    const KDTree& target_tree)
{
    const size_t count_a = source_size / 3;
    if (!source_data || count_a == 0 || source_size % 3 != 0 || target_tree.empty()) {
        return std::numeric_limits<double>::max();
    }
    double best = std::numeric_limits<double>::max();
    for (size_t index = 0; index < count_a; ++index) {
        const double x = source_data[index * 3];
        const double y = source_data[index * 3 + 1];
        const double z = source_data[index * 3 + 2];
        best = target_tree.nearest_sq_bounded(x, y, z, best);
        if (best == 0.0) break;
    }
    return best < std::numeric_limits<double>::max() ? std::sqrt(best) : best;
}

static std::pair<double, double> calculate_coverage_stats_with_tree(
    const double* source_data,
    size_t source_size,
    const KDTree& tree,
    double tolerance)
{
    const size_t source_count = source_size / 3;
    if (!source_data || source_count == 0 || source_size % 3 != 0 ||
        tree.empty() || !std::isfinite(tolerance) || tolerance < 0.0) {
        return {0.0, std::numeric_limits<double>::infinity()};
    }

    const double tolerance_sq = tolerance * tolerance;
    const unsigned int num_threads = adaptive_thread_count(source_count, source_count * 16);
    std::vector<double> thread_sums(num_threads, 0.0);
    std::vector<size_t> thread_counts(num_threads, 0);
    std::vector<size_t> thread_hits(num_threads, 0);

    auto worker = [&](unsigned int thread_id) {
        const size_t start = (source_count * thread_id) / num_threads;
        const size_t end = (source_count * (thread_id + 1)) / num_threads;
        double sum = 0.0;
        size_t valid_count = 0;
        size_t hits = 0;
        for (size_t index = start; index < end; ++index) {
            const double x = source_data[index * 3];
            const double y = source_data[index * 3 + 1];
            const double z = source_data[index * 3 + 2];
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) continue;
            const double nearest = tree.nearest_sq(x, y, z);
            if (!std::isfinite(nearest) || nearest == std::numeric_limits<double>::max()) continue;
            sum += std::sqrt(nearest);
            ++valid_count;
            if (nearest <= tolerance_sq) ++hits;
        }
        thread_sums[thread_id] = sum;
        thread_counts[thread_id] = valid_count;
        thread_hits[thread_id] = hits;
    };

    if (num_threads == 1) {
        worker(0);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(num_threads);
        for (unsigned int index = 0; index < num_threads; ++index) threads.emplace_back(worker, index);
        for (auto& thread : threads) thread.join();
    }

    double total_sum = 0.0;
    size_t total_count = 0;
    size_t total_hits = 0;
    for (unsigned int index = 0; index < num_threads; ++index) {
        total_sum += thread_sums[index];
        total_count += thread_counts[index];
        total_hits += thread_hits[index];
    }
    if (total_count == 0) return {0.0, std::numeric_limits<double>::infinity()};
    return {
        static_cast<double>(total_hits) / static_cast<double>(total_count),
        total_sum / static_cast<double>(total_count)
    };
}

static double calculate_avg_distance_raw(
    const double* lp_data, size_t lp_size,
    const double* hp_data, size_t hp_size)
{
    if (!hp_data || hp_size == 0 || hp_size % 3 != 0) {
        return std::numeric_limits<double>::max();
    }
    KDTree tree(hp_data, hp_size);
    return calculate_avg_distance_with_tree(lp_data, lp_size, tree);
}

class PointCloudIndex {
public:
    explicit PointCloudIndex(const py::object& target_verts_obj) {
        DoubleBufferView view(target_verts_obj);
        if (view.empty() || view.size % 3 != 0) {
            throw std::invalid_argument("PointCloudIndex requires complete XYZ points");
        }
        const double* ptr = view.data;
        const size_t sz = view.size;
        target_point_count_ = sz / 3;
        {
            py::gil_scoped_release release;
            tree_ = std::make_unique<KDTree>(ptr, sz);
        }
        if (!tree_ || tree_->empty()) {
            throw std::invalid_argument("PointCloudIndex requires at least one finite XYZ point");
        }
    }

    PointCloudIndex(const PointCloudIndex&) = delete;
    PointCloudIndex& operator=(const PointCloudIndex&) = delete;
    PointCloudIndex(PointCloudIndex&&) = delete;
    PointCloudIndex& operator=(PointCloudIndex&&) = delete;

    double average_distance(const py::object& source_verts_obj) const {
        DoubleBufferView view(source_verts_obj);
        py::gil_scoped_release release;
        return calculate_avg_distance_with_tree(view.data, view.size, *tree_);
    }

    double min_distance(const py::object& source_verts_obj) const {
        DoubleBufferView view(source_verts_obj);
        py::gil_scoped_release release;
        return calculate_min_distance_with_tree(view.data, view.size, *tree_);
    }

    std::pair<double, double> coverage_stats(const py::object& source_verts_obj, double tolerance) const {
        DoubleBufferView view(source_verts_obj);
        py::gil_scoped_release release;
        return calculate_coverage_stats_with_tree(view.data, view.size, *tree_, tolerance);
    }

    size_t target_point_count() const noexcept {
        return target_point_count_;
    }

private:
    size_t target_point_count_ = 0;
    std::unique_ptr<KDTree> tree_;
};

static double py_calculate_avg_distance(const py::object& lp_obj, const py::object& hp_obj) {
    DoubleBufferView lp(lp_obj);
    DoubleBufferView hp(hp_obj);
    py::gil_scoped_release release;
    return calculate_avg_distance_raw(lp.data, lp.size, hp.data, hp.size);
}

static double py_calculate_bidirectional_avg_distance(const py::object& a_obj, const py::object& b_obj) {
    DoubleBufferView a(a_obj);
    DoubleBufferView b(b_obj);
    py::gil_scoped_release release;
    if (a.empty() || b.empty() || a.size % 3 != 0 || b.size % 3 != 0) {
        return std::numeric_limits<double>::max();
    }
    const double forward = calculate_avg_distance_raw(a.data, a.size, b.data, b.size);
    const double backward = calculate_avg_distance_raw(b.data, b.size, a.data, a.size);
    return (forward + backward) * 0.5;
}

static double py_calculate_min_distance(const py::object& a_obj, const py::object& b_obj) {
    DoubleBufferView a(a_obj);
    DoubleBufferView b(b_obj);
    py::gil_scoped_release release;
    if (a.empty() || b.empty() || a.size % 3 != 0 || b.size % 3 != 0) {
        return std::numeric_limits<double>::max();
    }
    // Build the tree on the larger cloud when beneficial, or keep B indexed
    // if similar size; symmetry of min(a, b) means min(A, B) == min(B, A).
    if (a.size > b.size) {
        KDTree tree(a.data, a.size);
        return calculate_min_distance_with_tree(b.data, b.size, tree);
    }
    KDTree tree(b.data, b.size);
    return calculate_min_distance_with_tree(a.data, a.size, tree);
}

static std::pair<double, double> py_calculate_coverage_stats(
    const py::object& source_obj,
    const py::object& target_obj,
    double tolerance)
{
    DoubleBufferView source(source_obj);
    DoubleBufferView target(target_obj);
    py::gil_scoped_release release;
    if (source.empty() || target.empty() || source.size % 3 != 0 || target.size % 3 != 0 ||
        !std::isfinite(tolerance) || tolerance < 0.0) {
        return {0.0, std::numeric_limits<double>::infinity()};
    }
    KDTree tree(target.data, target.size);
    return calculate_coverage_stats_with_tree(source.data, source.size, tree, tolerance);
}

// ============================================================================
// 2. HP ANALYSIS & COLLISION DETECTION
// ============================================================================

static bool check_mesh_collision_raw(
    const double* a_data, size_t a_size,
    const double* b_data, size_t b_size,
    double threshold)
{
    if (!a_data || !b_data || a_size == 0 || b_size == 0 ||
        a_size % 3 != 0 || b_size % 3 != 0 ||
        !std::isfinite(threshold) || threshold <= 0.0) {
        return false;
    }

    // Index the smaller cloud in the spatial hash grid to minimize memory and
    // build cost while keeping exact same collision predicate.
    const double* grid_pts = a_data;
    size_t grid_count = a_size / 3;
    const double* query_pts = b_data;
    size_t query_count = b_size / 3;
    if (grid_count > query_count) {
        std::swap(grid_pts, query_pts);
        std::swap(grid_count, query_count);
    }

    const double inv_cell = 1.0 / threshold;
    const double threshold_sq = threshold * threshold;
    std::unordered_map<std::tuple<long long, long long, long long>, std::vector<size_t>, PosHash> grid;
    grid.reserve(grid_count * 2);

    for (size_t index = 0; index < grid_count; ++index) {
        const double x = grid_pts[index * 3];
        const double y = grid_pts[index * 3 + 1];
        const double z = grid_pts[index * 3 + 2];
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) continue;
        const long long gx = static_cast<long long>(std::floor(x * inv_cell));
        const long long gy = static_cast<long long>(std::floor(y * inv_cell));
        const long long gz = static_cast<long long>(std::floor(z * inv_cell));
        grid[{gx, gy, gz}].push_back(index);
    }

    for (size_t index = 0; index < query_count; ++index) {
        const double x = query_pts[index * 3];
        const double y = query_pts[index * 3 + 1];
        const double z = query_pts[index * 3 + 2];
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) continue;
        const long long gx = static_cast<long long>(std::floor(x * inv_cell));
        const long long gy = static_cast<long long>(std::floor(y * inv_cell));
        const long long gz = static_cast<long long>(std::floor(z * inv_cell));

        for (long long dx = -1; dx <= 1; ++dx) {
            for (long long dy = -1; dy <= 1; ++dy) {
                for (long long dz = -1; dz <= 1; ++dz) {
                    const auto found = grid.find({gx + dx, gy + dy, gz + dz});
                    if (found == grid.end()) continue;
                    for (size_t candidate : found->second) {
                        const double ddx = x - grid_pts[candidate * 3];
                        const double ddy = y - grid_pts[candidate * 3 + 1];
                        const double ddz = z - grid_pts[candidate * 3 + 2];
                        if (ddx * ddx + ddy * ddy + ddz * ddz <= threshold_sq) return true;
                    }
                }
            }
        }
    }
    return false;
}

static bool py_check_mesh_collision(const py::object& a_obj, const py::object& b_obj, double threshold) {
    DoubleBufferView a(a_obj);
    DoubleBufferView b(b_obj);
    py::gil_scoped_release release;
    return check_mesh_collision_raw(a.data, a.size, b.data, b.size, threshold);
}

static bool are_symmetric_axis(
    const double* verts_a,
    const double* verts_b,
    size_t count,
    int axis,
    double tolerance,
    double min_match_ratio)
{
    if (count == 0) return false;

    double center_a = 0.0;
    double center_b = 0.0;
    for (size_t i = 0; i < count; ++i) {
        center_a += verts_a[i * 3 + static_cast<size_t>(axis)];
        center_b += verts_b[i * 3 + static_cast<size_t>(axis)];
    }
    center_a /= static_cast<double>(count);
    center_b /= static_cast<double>(count);

    const double mirror_plane = (center_a + center_b) * 0.5;
    const double cell_size = std::max(tolerance, 1e-9);
    const double inv_cell = 1.0 / cell_size;
    const double tolerance_sq = tolerance * tolerance;

    std::unordered_map<std::tuple<long long, long long, long long>, std::vector<size_t>, PosHash> grid;
    grid.reserve(count * 2);

    for (size_t i = 0; i < count; ++i) {
        const double x = verts_b[i * 3];
        const double y = verts_b[i * 3 + 1];
        const double z = verts_b[i * 3 + 2];
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) continue;
        const long long gx = static_cast<long long>(std::floor(x * inv_cell));
        const long long gy = static_cast<long long>(std::floor(y * inv_cell));
        const long long gz = static_cast<long long>(std::floor(z * inv_cell));
        grid[{gx, gy, gz}].push_back(i);
    }

    std::vector<unsigned char> used(count, 0);
    size_t matched = 0;
    const size_t min_required = static_cast<size_t>(std::ceil(min_match_ratio * static_cast<double>(count)));

    for (size_t i = 0; i < count; ++i) {
        // Early exit if remaining vertices can no longer satisfy min_match_ratio.
        if (matched + (count - i) < min_required) return false;

        double p[3] = {verts_a[i * 3], verts_a[i * 3 + 1], verts_a[i * 3 + 2]};
        if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2])) continue;
        p[axis] = mirror_plane * 2.0 - p[axis];

        const long long gx = static_cast<long long>(std::floor(p[0] * inv_cell));
        const long long gy = static_cast<long long>(std::floor(p[1] * inv_cell));
        const long long gz = static_cast<long long>(std::floor(p[2] * inv_cell));

        bool found = false;
        for (int dx = -1; dx <= 1 && !found; ++dx) {
            for (int dy = -1; dy <= 1 && !found; ++dy) {
                for (int dz = -1; dz <= 1 && !found; ++dz) {
                    auto it = grid.find({gx + dx, gy + dy, gz + dz});
                    if (it == grid.end()) continue;
                    for (size_t idx : it->second) {
                        if (used[idx]) continue;
                        const double ddx = p[0] - verts_b[idx * 3];
                        const double ddy = p[1] - verts_b[idx * 3 + 1];
                        const double ddz = p[2] - verts_b[idx * 3 + 2];
                        if ((ddx * ddx + ddy * ddy + ddz * ddz) <= tolerance_sq) {
                            used[idx] = 1;
                            ++matched;
                            found = true;
                            break;
                        }
                    }
                }
            }
        }
    }

    return (static_cast<double>(matched) / static_cast<double>(count)) >= min_match_ratio;
}

static bool py_are_symmetric(const py::object& a_obj, const py::object& b_obj, double tolerance) {
    DoubleBufferView a(a_obj);
    DoubleBufferView b(b_obj);
    py::gil_scoped_release release;
    if (a.size < 9 || b.size < 9) return false;
    if ((a.size % 3) != 0 || (b.size % 3) != 0) return false;
    const size_t count = a.size / 3;
    if (count != (b.size / 3)) return false;

    const double safe_tolerance = std::max(tolerance, 1e-9);
    const double min_match_ratio = 0.85;
    for (int axis = 0; axis < 3; ++axis) {
        if (are_symmetric_axis(a.data, b.data, count, axis, safe_tolerance, min_match_ratio)) {
            return true;
        }
    }
    return false;
}

static std::string generate_fingerprint_data_raw(
    const double* verts, size_t verts_size,
    const double* center, size_t center_size)
{
    if (!verts || !center || verts_size < 3 || center_size < 3 || verts_size % 3 != 0) return "empty";

    const double cx = center[0];
    const double cy = center[1];
    const double cz = center[2];

    const size_t num_verts = verts_size / 3;
    std::vector<double> distances;
    distances.reserve(num_verts);

    for (size_t i = 0; i < num_verts; ++i) {
        const double dx = verts[i * 3] - cx;
        const double dy = verts[i * 3 + 1] - cy;
        const double dz = verts[i * 3 + 2] - cz;
        distances.push_back(std::sqrt(dx * dx + dy * dy + dz * dz));
    }

    std::sort(distances.begin(), distances.end());

    std::ostringstream oss;
    oss << "v" << num_verts;
    const int num_samples = 20;
    for (int i = 0; i <= num_samples; ++i) {
        const size_t idx = (static_cast<size_t>(i) * (num_verts - 1)) / static_cast<size_t>(num_samples);
        oss << "_" << std::fixed << std::setprecision(4) << distances[idx];
    }
    return oss.str();
}

static std::string py_generate_fingerprint_data(const py::object& verts_obj, const py::object& center_obj) {
    DoubleBufferView verts(verts_obj);
    DoubleBufferView center(center_obj);
    py::gil_scoped_release release;
    return generate_fingerprint_data_raw(verts.data, verts.size, center.data, center.size);
}

static int resolve_hp_collision_raw(
    const double* hp_verts, size_t hp_size,
    const std::vector<std::pair<const double*, size_t>>& lp_candidates)
{
    const size_t hp_count = hp_size / 3;
    if (!hp_verts || hp_count == 0 || hp_size % 3 != 0 || lp_candidates.empty()) return 0;

    const size_t sample_step = std::max<size_t>(1, (hp_count + 119) / 120);
    std::vector<std::array<double, 3>> sampled_hp;
    sampled_hp.reserve(120);
    for (size_t i = 0; i < hp_count; i += sample_step) {
        const double x = hp_verts[i * 3];
        const double y = hp_verts[i * 3 + 1];
        const double z = hp_verts[i * 3 + 2];
        if (std::isfinite(x) && std::isfinite(y) && std::isfinite(z)) {
            sampled_hp.push_back({{x, y, z}});
        }
    }
    if (sampled_hp.empty()) return 0;

    int best_idx = -1;
    double min_total_distance = std::numeric_limits<double>::max();
    const size_t num_candidates = lp_candidates.size();

    for (size_t c = 0; c < num_candidates; ++c) {
        const double* lp_verts = lp_candidates[c].first;
        const size_t lp_size = lp_candidates[c].second;
        const size_t lp_count = lp_size / 3;
        if (!lp_verts || lp_count == 0 || lp_size % 3 != 0) continue;

        const size_t lp_step = std::max<size_t>(1, (lp_count + 249) / 250);
        const double abort_sum = (min_total_distance < std::numeric_limits<double>::max())
            ? min_total_distance * static_cast<double>(sampled_hp.size())
            : std::numeric_limits<double>::max();

        double sum_distance = 0.0;
        size_t samples_checked = 0;
        bool pruned = false;

        for (const auto& hp_pt : sampled_hp) {
            double min_v_dist = std::numeric_limits<double>::max();
            for (size_t j = 0; j < lp_count; j += lp_step) {
                const double lx = lp_verts[j * 3];
                const double ly = lp_verts[j * 3 + 1];
                const double lz = lp_verts[j * 3 + 2];
                if (!std::isfinite(lx) || !std::isfinite(ly) || !std::isfinite(lz)) continue;
                const double dx = hp_pt[0] - lx;
                const double dy = hp_pt[1] - ly;
                const double dz = hp_pt[2] - lz;
                const double d2 = dx * dx + dy * dy + dz * dz;
                if (d2 < min_v_dist) {
                    min_v_dist = d2;
                }
            }
            if (min_v_dist < std::numeric_limits<double>::max()) {
                sum_distance += std::sqrt(min_v_dist);
                ++samples_checked;
                if (sum_distance >= abort_sum) {
                    pruned = true;
                    break;
                }
            }
        }

        if (pruned || samples_checked == 0) continue;
        const double avg_distance = sum_distance / static_cast<double>(samples_checked);
        if (avg_distance < min_total_distance) {
            min_total_distance = avg_distance;
            best_idx = static_cast<int>(c);
        }
    }

    return best_idx;
}

static int py_resolve_hp_collision(const py::object& hp_obj, const py::sequence& lp_candidates_obj) {
    DoubleBufferView hp(hp_obj);
    std::vector<std::unique_ptr<DoubleBufferView>> views;
    std::vector<std::pair<const double*, size_t>> raw_candidates;
    views.reserve(py::len(lp_candidates_obj));
    raw_candidates.reserve(py::len(lp_candidates_obj));
    for (const auto& item : lp_candidates_obj) {
        auto view = std::make_unique<DoubleBufferView>(py::reinterpret_borrow<py::object>(item));
        raw_candidates.emplace_back(view->data, view->size);
        views.push_back(std::move(view));
    }
    py::gil_scoped_release release;
    return resolve_hp_collision_raw(hp.data, hp.size, raw_candidates);
}

// ============================================================================
// 3. SHAPE ANALYSIS (PCA + CENTROIDS) & VERTEX OWNERSHIP
// ============================================================================

static std::vector<std::tuple<int, int, double, double, int, double>> calculate_vertex_owner_scores(
    const std::vector<std::vector<double>>& lp_point_sets,
    const std::vector<std::vector<double>>& hp_point_sets,
    const std::vector<std::pair<int, int>>& candidate_pairs)
{
    const size_t lp_count = lp_point_sets.size();
    const size_t hp_count = hp_point_sets.size();
    std::vector<std::vector<int>> hp_candidates_by_lp(lp_count);
    std::vector<std::vector<int>> lp_candidates_by_hp(hp_count);

    for (const auto& pair : candidate_pairs) {
        const int lp_idx = pair.first;
        const int hp_idx = pair.second;
        if (lp_idx < 0 || hp_idx < 0) continue;
        if (static_cast<size_t>(lp_idx) >= lp_count || static_cast<size_t>(hp_idx) >= hp_count) continue;
        auto& hp_candidates = hp_candidates_by_lp[static_cast<size_t>(lp_idx)];
        if (std::find(hp_candidates.begin(), hp_candidates.end(), hp_idx) == hp_candidates.end()) hp_candidates.push_back(hp_idx);
        auto& lp_candidates = lp_candidates_by_hp[static_cast<size_t>(hp_idx)];
        if (std::find(lp_candidates.begin(), lp_candidates.end(), lp_idx) == lp_candidates.end()) lp_candidates.push_back(lp_idx);
    }

    std::vector<std::unique_ptr<KDTree>> lp_trees(lp_count);
    std::vector<std::unique_ptr<KDTree>> hp_trees(hp_count);
    for (size_t index = 0; index < lp_count; ++index) {
        if (!lp_candidates_by_hp.empty() && !hp_candidates_by_lp[index].empty()) {
            lp_trees[index] = std::make_unique<KDTree>(lp_point_sets[index]);
        }
    }
    for (size_t index = 0; index < hp_count; ++index) {
        if (!lp_candidates_by_hp[index].empty()) {
            hp_trees[index] = std::make_unique<KDTree>(hp_point_sets[index]);
        }
    }

    std::vector<std::unordered_map<int, double>> lp_claim(lp_count);
    std::vector<std::unordered_map<int, double>> hp_owner_by_hp(hp_count);

    const unsigned int lp_threads = adaptive_thread_count(lp_count, lp_count * 1000);
    auto lp_worker = [&](unsigned int thread_id) {
        const size_t start = (lp_count * thread_id) / lp_threads;
        const size_t end = (lp_count * (thread_id + 1)) / lp_threads;
        for (size_t lp_idx = start; lp_idx < end; ++lp_idx) {
            const auto& lp_points = lp_point_sets[lp_idx];
            const auto& candidates = hp_candidates_by_lp[lp_idx];
            const size_t point_count = lp_points.size() / 3;
            if (point_count == 0 || candidates.empty()) continue;

            std::unordered_map<int, size_t> counts;
            for (int hp_idx : candidates) counts[hp_idx] = 0;
            for (size_t p = 0; p < point_count; ++p) {
                const double px = lp_points[p * 3];
                const double py = lp_points[p * 3 + 1];
                const double pz = lp_points[p * 3 + 2];
                int best_hp = -1;
                double best_dist = std::numeric_limits<double>::max();
                for (int hp_idx : candidates) {
                    const KDTree* tree = hp_trees[static_cast<size_t>(hp_idx)].get();
                    if (!tree || tree->empty()) continue;
                    const double distance = tree->nearest_sq_bounded(px, py, pz, best_dist);
                    if (distance < best_dist) {
                        best_dist = distance;
                        best_hp = hp_idx;
                    }
                }
                if (best_hp >= 0) counts[best_hp]++;
            }
            for (int hp_idx : candidates) {
                lp_claim[lp_idx][hp_idx] = (static_cast<double>(counts[hp_idx]) / static_cast<double>(point_count)) * 100.0;
            }
        }
    };

    if (lp_threads == 1) {
        lp_worker(0);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(lp_threads);
        for (unsigned int index = 0; index < lp_threads; ++index) threads.emplace_back(lp_worker, index);
        for (auto& thread : threads) thread.join();
    }

    const unsigned int hp_threads = adaptive_thread_count(hp_count, hp_count * 1000);
    auto hp_worker = [&](unsigned int thread_id) {
        const size_t start = (hp_count * thread_id) / hp_threads;
        const size_t end = (hp_count * (thread_id + 1)) / hp_threads;
        for (size_t hp_idx = start; hp_idx < end; ++hp_idx) {
            const auto& hp_points = hp_point_sets[hp_idx];
            const auto& candidates = lp_candidates_by_hp[hp_idx];
            const size_t point_count = hp_points.size() / 3;
            if (point_count == 0 || candidates.empty()) continue;

            std::unordered_map<int, size_t> counts;
            for (int lp_idx : candidates) counts[lp_idx] = 0;
            for (size_t p = 0; p < point_count; ++p) {
                const double px = hp_points[p * 3];
                const double py = hp_points[p * 3 + 1];
                const double pz = hp_points[p * 3 + 2];
                int best_lp = -1;
                double best_dist = std::numeric_limits<double>::max();
                for (int lp_idx : candidates) {
                    const KDTree* tree = lp_trees[static_cast<size_t>(lp_idx)].get();
                    if (!tree || tree->empty()) continue;
                    const double distance = tree->nearest_sq_bounded(px, py, pz, best_dist);
                    if (distance < best_dist) {
                        best_dist = distance;
                        best_lp = lp_idx;
                    }
                }
                if (best_lp >= 0) counts[best_lp]++;
            }
            for (int lp_idx : candidates) {
                hp_owner_by_hp[hp_idx][lp_idx] = (static_cast<double>(counts[lp_idx]) / static_cast<double>(point_count)) * 100.0;
            }
        }
    };

    if (hp_threads == 1) {
        hp_worker(0);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(hp_threads);
        for (unsigned int index = 0; index < hp_threads; ++index) threads.emplace_back(hp_worker, index);
        for (auto& thread : threads) thread.join();
    }

    std::vector<int> owner_lp_by_hp(hp_count, -1);
    std::vector<double> owner_pct_by_hp(hp_count, 0.0);
    for (size_t hp_idx = 0; hp_idx < hp_count; ++hp_idx) {
        for (const auto& item : hp_owner_by_hp[hp_idx]) {
            if (owner_lp_by_hp[hp_idx] < 0 || item.second > owner_pct_by_hp[hp_idx]) {
                owner_lp_by_hp[hp_idx] = item.first;
                owner_pct_by_hp[hp_idx] = item.second;
            }
        }
    }

    std::vector<std::tuple<int, int, double, double, int, double>> result;
    result.reserve(candidate_pairs.size());
    for (const auto& pair : candidate_pairs) {
        const int lp_idx = pair.first;
        const int hp_idx = pair.second;
        if (lp_idx < 0 || hp_idx < 0) continue;
        if (static_cast<size_t>(lp_idx) >= lp_count || static_cast<size_t>(hp_idx) >= hp_count) continue;
        const auto claim = lp_claim[static_cast<size_t>(lp_idx)].find(hp_idx);
        const auto owner = hp_owner_by_hp[static_cast<size_t>(hp_idx)].find(lp_idx);
        result.emplace_back(
            lp_idx,
            hp_idx,
            claim == lp_claim[static_cast<size_t>(lp_idx)].end() ? 0.0 : claim->second,
            owner == hp_owner_by_hp[static_cast<size_t>(hp_idx)].end() ? 0.0 : owner->second,
            owner_lp_by_hp[static_cast<size_t>(hp_idx)],
            owner_pct_by_hp[static_cast<size_t>(hp_idx)]);
    }
    return result;
}

static std::vector<std::tuple<int, int, double, double, int, double>> py_calculate_vertex_owner_scores(
    const std::vector<std::vector<double>>& lp_point_sets,
    const std::vector<std::vector<double>>& hp_point_sets,
    const std::vector<std::pair<int, int>>& candidate_pairs)
{
    py::gil_scoped_release release;
    return calculate_vertex_owner_scores(lp_point_sets, hp_point_sets, candidate_pairs);
}

static std::array<double, 3> symmetric_eigenvalues(double matrix[3][3]) {
    for (int iteration = 0; iteration < 18; ++iteration) {
        int p = 0;
        int q = 1;
        double largest = std::abs(matrix[0][1]);
        if (std::abs(matrix[0][2]) > largest) { p = 0; q = 2; largest = std::abs(matrix[0][2]); }
        if (std::abs(matrix[1][2]) > largest) { p = 1; q = 2; largest = std::abs(matrix[1][2]); }
        if (largest < 1e-15) break;

        const double angle = 0.5 * std::atan2(2.0 * matrix[p][q], matrix[q][q] - matrix[p][p]);
        const double cosine = std::cos(angle);
        const double sine = std::sin(angle);
        const double app = cosine * cosine * matrix[p][p] - 2.0 * sine * cosine * matrix[p][q] + sine * sine * matrix[q][q];
        const double aqq = sine * sine * matrix[p][p] + 2.0 * sine * cosine * matrix[p][q] + cosine * cosine * matrix[q][q];
        for (int index = 0; index < 3; ++index) {
            if (index == p || index == q) continue;
            const double aip = cosine * matrix[index][p] - sine * matrix[index][q];
            const double aiq = sine * matrix[index][p] + cosine * matrix[index][q];
            matrix[index][p] = matrix[p][index] = aip;
            matrix[index][q] = matrix[q][index] = aiq;
        }
        matrix[p][p] = app;
        matrix[q][q] = aqq;
        matrix[p][q] = matrix[q][p] = 0.0;
    }
    std::array<double, 3> values = {
        std::max(matrix[0][0], 0.0),
        std::max(matrix[1][1], 0.0),
        std::max(matrix[2][2], 0.0)
    };
    std::sort(values.begin(), values.end(), std::greater<double>());
    return values;
}

static MeshMetrics analyze_mesh_shape_raw(const double* verts, size_t verts_size) {
    MeshMetrics m;
    const size_t n = verts_size / 3;
    if (!verts || n < 3 || verts_size % 3 != 0) return m;

    double cx = 0.0, cy = 0.0, cz = 0.0;
    double min_x = verts[0], max_x = verts[0];
    double min_y = verts[1], max_y = verts[1];
    double min_z = verts[2], max_z = verts[2];

    for (size_t i = 0; i < verts_size; i += 3) {
        cx += verts[i]; cy += verts[i + 1]; cz += verts[i + 2];
        min_x = std::min(min_x, verts[i]); max_x = std::max(max_x, verts[i]);
        min_y = std::min(min_y, verts[i + 1]); max_y = std::max(max_y, verts[i + 1]);
        min_z = std::min(min_z, verts[i + 2]); max_z = std::max(max_z, verts[i + 2]);
    }
    cx /= static_cast<double>(n); cy /= static_cast<double>(n); cz /= static_cast<double>(n);

    const double geom_center_x = (min_x + max_x) * 0.5;
    const double geom_center_y = (min_y + max_y) * 0.5;
    const double geom_center_z = (min_z + max_z) * 0.5;

    const double sx = cx - geom_center_x;
    const double sy = cy - geom_center_y;
    const double sz = cz - geom_center_z;
    m.symmetry_score = std::sqrt(sx * sx + sy * sy + sz * sz);
    m.center = {geom_center_x, geom_center_y, geom_center_z};

    double covariance[3][3] = {{0.0, 0.0, 0.0}, {0.0, 0.0, 0.0}, {0.0, 0.0, 0.0}};
    for (size_t i = 0; i < verts_size; i += 3) {
        const double dx = verts[i] - cx;
        const double dy = verts[i + 1] - cy;
        const double dz = verts[i + 2] - cz;
        covariance[0][0] += dx * dx;
        covariance[0][1] += dx * dy;
        covariance[0][2] += dx * dz;
        covariance[1][1] += dy * dy;
        covariance[1][2] += dy * dz;
        covariance[2][2] += dz * dz;
    }
    covariance[1][0] = covariance[0][1];
    covariance[2][0] = covariance[0][2];
    covariance[2][1] = covariance[1][2];
    const double inverse_count = 1.0 / static_cast<double>(n);
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) covariance[row][column] *= inverse_count;
    }

    const std::array<double, 3> eigenvalues = symmetric_eigenvalues(covariance);
    const double reference = std::max(eigenvalues[0], 1e-18);
    const double secondary = std::max(eigenvalues[1], reference * 1e-12);
    m.elongation = std::sqrt(reference / secondary);
    m.dimensions = {
        std::sqrt(eigenvalues[0]),
        std::sqrt(eigenvalues[1]),
        std::sqrt(eigenvalues[2])
    };
    return m;
}

static MeshMetrics py_analyze_mesh_shape(const py::object& verts_obj) {
    DoubleBufferView verts(verts_obj);
    py::gil_scoped_release release;
    return analyze_mesh_shape_raw(verts.data, verts.size);
}

// ============================================================================
// 4. BVH-ACCELERATED BOUNDED PROXY SURFACE QUERIES
// ============================================================================

using SurfacePoint = std::array<double, 3>;

static SurfacePoint surface_sub(const SurfacePoint& a, const SurfacePoint& b) noexcept {
    return {{a[0] - b[0], a[1] - b[1], a[2] - b[2]}};
}

static double surface_dot(const SurfacePoint& a, const SurfacePoint& b) noexcept {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static double point_segment_distance_sq(const SurfacePoint& p, const SurfacePoint& a,
                                        const SurfacePoint& b) noexcept {
    const SurfacePoint ab = surface_sub(b, a);
    const SurfacePoint ap = surface_sub(p, a);
    const double length_sq = surface_dot(ab, ab);
    const double t = length_sq > 0.0 ? std::max(0.0, std::min(1.0, surface_dot(ap, ab) / length_sq)) : 0.0;
    const SurfacePoint offset = {{ap[0] - t * ab[0], ap[1] - t * ab[1], ap[2] - t * ab[2]}};
    return surface_dot(offset, offset);
}

static double point_triangle_distance_sq(const SurfacePoint& p, const SurfacePoint& a,
                                         const SurfacePoint& b, const SurfacePoint& c) noexcept {
    const SurfacePoint ab = surface_sub(b, a);
    const SurfacePoint ac = surface_sub(c, a);
    const SurfacePoint ap = surface_sub(p, a);
    const SurfacePoint cross = {{ab[1] * ac[2] - ab[2] * ac[1],
                                ab[2] * ac[0] - ab[0] * ac[2],
                                ab[0] * ac[1] - ab[1] * ac[0]}};
    const double edge_scale = std::max(surface_dot(ab, ab), surface_dot(ac, ac));
    if (surface_dot(cross, cross) <= edge_scale * edge_scale * 1e-24) {
        return std::min(point_segment_distance_sq(p, a, b),
                        std::min(point_segment_distance_sq(p, a, c), point_segment_distance_sq(p, b, c)));
    }
    const double d1 = surface_dot(ab, ap), d2 = surface_dot(ac, ap);
    if (d1 <= 0.0 && d2 <= 0.0) return surface_dot(ap, ap);
    const SurfacePoint bp = surface_sub(p, b);
    const double d3 = surface_dot(ab, bp), d4 = surface_dot(ac, bp);
    if (d3 >= 0.0 && d4 <= d3) return surface_dot(bp, bp);
    const double vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) return point_segment_distance_sq(p, a, b);
    const SurfacePoint cp = surface_sub(p, c);
    const double d5 = surface_dot(ab, cp), d6 = surface_dot(ac, cp);
    if (d6 >= 0.0 && d5 <= d6) return surface_dot(cp, cp);
    const double vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) return point_segment_distance_sq(p, a, c);
    const double va = d3 * d6 - d5 * d4;
    if (va <= 0.0 && d4 >= d3 && d5 >= d6) return point_segment_distance_sq(p, b, c);
    const double denom = va + vb + vc;
    const double v = vb / denom, w = vc / denom;
    const SurfacePoint offset = {{ap[0] - v * ab[0] - w * ac[0],
                                  ap[1] - v * ab[1] - w * ac[1],
                                  ap[2] - v * ab[2] - w * ac[2]}};
    return std::max(0.0, surface_dot(offset, offset));
}

struct SurfaceTriangle {
    SurfacePoint a, b, c, minimum, maximum, centroid;
};

struct SurfaceBVHNode {
    SurfacePoint minimum;
    SurfacePoint maximum;
    int left = -1;
    int right = -1;
    size_t start = 0;
    size_t count = 0;
};

static inline double aabb_point_distance_sq(
    const SurfacePoint& minimum,
    const SurfacePoint& maximum,
    const SurfacePoint& point) noexcept
{
    double dist_sq = 0.0;
    for (size_t axis = 0; axis < 3; ++axis) {
        const double gap = std::max(0.0, std::max(minimum[axis] - point[axis], point[axis] - maximum[axis]));
        dist_sq += gap * gap;
    }
    return dist_sq;
}

class SurfaceBVH {
public:
    explicit SurfaceBVH(std::vector<SurfaceTriangle> triangles)
        : triangles_(std::move(triangles)), root_(-1) {
        if (triangles_.empty()) return;
        nodes_.reserve(triangles_.size() * 2);
        root_ = build(0, triangles_.size());
    }

    double nearest_distance_sq(const SurfacePoint& point) const noexcept {
        if (root_ < 0) return std::numeric_limits<double>::infinity();
        double best_sq = std::numeric_limits<double>::infinity();

        int node_stack[64];
        double bound_stack[64];
        int sp = 0;
        node_stack[sp] = root_;
        bound_stack[sp] = aabb_point_distance_sq(
            nodes_[static_cast<size_t>(root_)].minimum,
            nodes_[static_cast<size_t>(root_)].maximum,
            point);
        ++sp;

        while (sp > 0) {
            --sp;
            if (bound_stack[sp] >= best_sq) continue;
            const SurfaceBVHNode& node = nodes_[static_cast<size_t>(node_stack[sp])];
            if (node.count > 0) {
                const size_t end = node.start + node.count;
                for (size_t i = node.start; i < end; ++i) {
                    const SurfaceTriangle& tri = triangles_[i];
                    if (aabb_point_distance_sq(tri.minimum, tri.maximum, point) >= best_sq) continue;
                    const double d_sq = point_triangle_distance_sq(point, tri.a, tri.b, tri.c);
                    if (d_sq < best_sq) {
                        best_sq = d_sq;
                        if (best_sq == 0.0) return 0.0;
                    }
                }
                continue;
            }

            const int left = node.left;
            const int right = node.right;
            const double lb_left = (left >= 0)
                ? aabb_point_distance_sq(nodes_[static_cast<size_t>(left)].minimum,
                                         nodes_[static_cast<size_t>(left)].maximum, point)
                : std::numeric_limits<double>::infinity();
            const double lb_right = (right >= 0)
                ? aabb_point_distance_sq(nodes_[static_cast<size_t>(right)].minimum,
                                         nodes_[static_cast<size_t>(right)].maximum, point)
                : std::numeric_limits<double>::infinity();

            // Push the farther child first so the closer child is popped first.
            if (lb_left <= lb_right) {
                if (lb_right < best_sq && sp < 64) {
                    node_stack[sp] = right;
                    bound_stack[sp] = lb_right;
                    ++sp;
                }
                if (lb_left < best_sq && sp < 64) {
                    node_stack[sp] = left;
                    bound_stack[sp] = lb_left;
                    ++sp;
                }
            } else {
                if (lb_left < best_sq && sp < 64) {
                    node_stack[sp] = left;
                    bound_stack[sp] = lb_left;
                    ++sp;
                }
                if (lb_right < best_sq && sp < 64) {
                    node_stack[sp] = right;
                    bound_stack[sp] = lb_right;
                    ++sp;
                }
            }
        }
        return best_sq;
    }

private:
    std::vector<SurfaceTriangle> triangles_;
    std::vector<SurfaceBVHNode> nodes_;
    int root_;

    int build(size_t start, size_t end) {
        const int node_idx = static_cast<int>(nodes_.size());
        nodes_.emplace_back();

        SurfacePoint bmin = triangles_[start].minimum;
        SurfacePoint bmax = triangles_[start].maximum;
        SurfacePoint cmin = triangles_[start].centroid;
        SurfacePoint cmax = triangles_[start].centroid;
        for (size_t i = start + 1; i < end; ++i) {
            for (size_t axis = 0; axis < 3; ++axis) {
                if (triangles_[i].minimum[axis] < bmin[axis]) bmin[axis] = triangles_[i].minimum[axis];
                if (triangles_[i].maximum[axis] > bmax[axis]) bmax[axis] = triangles_[i].maximum[axis];
                if (triangles_[i].centroid[axis] < cmin[axis]) cmin[axis] = triangles_[i].centroid[axis];
                if (triangles_[i].centroid[axis] > cmax[axis]) cmax[axis] = triangles_[i].centroid[axis];
            }
        }

        nodes_[static_cast<size_t>(node_idx)].minimum = bmin;
        nodes_[static_cast<size_t>(node_idx)].maximum = bmax;

        const size_t count = end - start;
        if (count <= 4) {
            nodes_[static_cast<size_t>(node_idx)].start = start;
            nodes_[static_cast<size_t>(node_idx)].count = count;
            return node_idx;
        }

        size_t axis = 0;
        double best_span = cmax[0] - cmin[0];
        if (cmax[1] - cmin[1] > best_span) { axis = 1; best_span = cmax[1] - cmin[1]; }
        if (cmax[2] - cmin[2] > best_span) { axis = 2; }

        const size_t mid = start + count / 2;
        std::nth_element(
            triangles_.begin() + static_cast<std::ptrdiff_t>(start),
            triangles_.begin() + static_cast<std::ptrdiff_t>(mid),
            triangles_.begin() + static_cast<std::ptrdiff_t>(end),
            [axis](const SurfaceTriangle& a, const SurfaceTriangle& b) {
                return a.centroid[axis] < b.centroid[axis];
            }
        );

        const int left = build(start, mid);
        const int right = build(mid, end);
        nodes_[static_cast<size_t>(node_idx)].left = left;
        nodes_[static_cast<size_t>(node_idx)].right = right;
        return node_idx;
    }
};

static std::pair<double, double> calculate_surface_direction_raw(
        const double* samples, size_t samples_size,
        const double* triangles, size_t triangles_size,
        double tolerance)
{
    const size_t sample_count = samples_size / 3;
    const size_t triangle_count = triangles_size / 9;
    const auto invalid = std::make_pair(std::numeric_limits<double>::infinity(), 0.0);
    if (!samples || !triangles || sample_count == 0 || triangle_count == 0 ||
        samples_size % 3 != 0 || triangles_size % 9 != 0 ||
        !std::isfinite(tolerance) || tolerance < 0.0) {
        return invalid;
    }
    for (size_t i = 0; i < samples_size; ++i) {
        if (!std::isfinite(samples[i])) return invalid;
    }
    for (size_t i = 0; i < triangles_size; ++i) {
        if (!std::isfinite(triangles[i])) return invalid;
    }

    std::vector<SurfaceTriangle> records;
    records.reserve(triangle_count);
    for (size_t index = 0; index < triangle_count; ++index) {
        const size_t base = index * 9;
        SurfaceTriangle triangle;
        for (size_t axis = 0; axis < 3; ++axis) {
            triangle.a[axis] = triangles[base + axis];
            triangle.b[axis] = triangles[base + 3 + axis];
            triangle.c[axis] = triangles[base + 6 + axis];
            triangle.minimum[axis] = std::min(triangle.a[axis], std::min(triangle.b[axis], triangle.c[axis]));
            triangle.maximum[axis] = std::max(triangle.a[axis], std::max(triangle.b[axis], triangle.c[axis]));
            triangle.centroid[axis] = (triangle.a[axis] + triangle.b[axis] + triangle.c[axis]) * (1.0 / 3.0);
        }
        records.push_back(triangle);
    }

    const SurfaceBVH bvh(std::move(records));
    const double tolerance_sq = tolerance * tolerance;
    const size_t estimated_work = sample_count * std::max<size_t>(16, static_cast<size_t>(std::log2(static_cast<double>(triangle_count) + 2.0)) * 8);
    const unsigned int count = adaptive_thread_count(sample_count, estimated_work);
    std::vector<double> sums(count, 0.0);
    std::vector<size_t> hits(count, 0);

    auto evaluate = [&](unsigned int thread_id) {
        const size_t start = sample_count * thread_id / count;
        const size_t end = sample_count * (thread_id + 1) / count;
        double local_sum = 0.0;
        size_t local_hits = 0;
        for (size_t index = start; index < end; ++index) {
            const SurfacePoint point = {{samples[index * 3], samples[index * 3 + 1], samples[index * 3 + 2]}};
            const double best_sq = bvh.nearest_distance_sq(point);
            local_sum += std::sqrt(best_sq);
            if (best_sq <= tolerance_sq) ++local_hits;
        }
        sums[thread_id] = local_sum;
        hits[thread_id] = local_hits;
    };

    if (count == 1) {
        evaluate(0);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(count);
        for (unsigned int index = 0; index < count; ++index) threads.emplace_back(evaluate, index);
        for (auto& thread : threads) thread.join();
    }
    return {
        std::accumulate(sums.begin(), sums.end(), 0.0) / static_cast<double>(sample_count),
        static_cast<double>(std::accumulate(hits.begin(), hits.end(), static_cast<size_t>(0))) / static_cast<double>(sample_count)
    };
}

static py::dict py_calculate_surface_match(
        const py::object& hp_samples_obj, const py::object& hp_triangles_obj,
        const py::object& lp_samples_obj, const py::object& lp_triangles_obj,
        double tolerance)
{
    DoubleBufferView hp_samples(hp_samples_obj);
    DoubleBufferView hp_triangles(hp_triangles_obj);
    DoubleBufferView lp_samples(lp_samples_obj);
    DoubleBufferView lp_triangles(lp_triangles_obj);
    std::pair<double, double> hp_to_lp, lp_to_hp;
    {
        py::gil_scoped_release release;
        hp_to_lp = calculate_surface_direction_raw(
            hp_samples.data, hp_samples.size, lp_triangles.data, lp_triangles.size, tolerance);
        lp_to_hp = calculate_surface_direction_raw(
            lp_samples.data, lp_samples.size, hp_triangles.data, hp_triangles.size, tolerance);
    }
    py::dict result;
    result["hp_to_lp_distance"] = hp_to_lp.first;
    result["lp_to_hp_distance"] = lp_to_hp.first;
    result["hp_coverage"] = hp_to_lp.second;
    result["lp_coverage"] = lp_to_hp.second;
    result["average_distance"] = (hp_to_lp.first + lp_to_hp.first) * 0.5;
    result["coverage"] = std::min(hp_to_lp.second, lp_to_hp.second);
    return result;
}

// ============================================================================
// 5. ROTATION- AND SCALE-INVARIANT SHAPE METRICS (V2)
// ============================================================================

static void jacobi_eigen_3x3(double matrix[3][3], double vectors[3][3]) {
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            vectors[row][col] = row == col ? 1.0 : 0.0;
        }
    }

    for (int iteration = 0; iteration < 24; ++iteration) {
        int p = 0;
        int q = 1;
        double largest = std::fabs(matrix[0][1]);
        if (std::fabs(matrix[0][2]) > largest) {
            p = 0;
            q = 2;
            largest = std::fabs(matrix[0][2]);
        }
        if (std::fabs(matrix[1][2]) > largest) {
            p = 1;
            q = 2;
            largest = std::fabs(matrix[1][2]);
        }
        const double matrix_scale = std::max(std::fabs(matrix[0][0]),
            std::max(std::fabs(matrix[1][1]), std::fabs(matrix[2][2])));
        if (largest <= std::max(matrix_scale * 1e-14, 1e-300)) break;

        const double angle = 0.5 * std::atan2(
            2.0 * matrix[p][q], matrix[q][q] - matrix[p][p]);
        const double c = std::cos(angle);
        const double s = std::sin(angle);
        const double app = matrix[p][p];
        const double aqq = matrix[q][q];
        const double apq = matrix[p][q];

        matrix[p][p] = c * c * app - 2.0 * s * c * apq + s * s * aqq;
        matrix[q][q] = s * s * app + 2.0 * s * c * apq + c * c * aqq;
        matrix[p][q] = matrix[q][p] = 0.0;

        for (int axis = 0; axis < 3; ++axis) {
            if (axis == p || axis == q) continue;
            const double aip = matrix[axis][p];
            const double aiq = matrix[axis][q];
            matrix[axis][p] = matrix[p][axis] = c * aip - s * aiq;
            matrix[axis][q] = matrix[q][axis] = s * aip + c * aiq;
        }
        for (int row = 0; row < 3; ++row) {
            const double vip = vectors[row][p];
            const double viq = vectors[row][q];
            vectors[row][p] = c * vip - s * viq;
            vectors[row][q] = s * vip + c * viq;
        }
    }
}

static MeshMetrics analyze_mesh_shape_v2_raw(const double* verts, size_t verts_size) {
    MeshMetrics metrics;
    metrics.elongation = 1.0;
    metrics.symmetry_score = 0.0;
    metrics.dimensions = {0.0, 0.0, 0.0};
    metrics.center = {0.0, 0.0, 0.0};

    const size_t point_count = verts_size / 3;
    if (!verts || point_count < 3 || verts_size % 3 != 0) return metrics;
    for (size_t i = 0; i < verts_size; ++i) {
        if (!std::isfinite(verts[i])) throw std::invalid_argument("Shape metrics require finite XYZ points");
    }

    double center[3] = {0.0, 0.0, 0.0};
    for (size_t point = 0; point < point_count; ++point) {
        center[0] += verts[point * 3];
        center[1] += verts[point * 3 + 1];
        center[2] += verts[point * 3 + 2];
    }
    const double inv_count = 1.0 / static_cast<double>(point_count);
    for (int axis = 0; axis < 3; ++axis) {
        center[axis] *= inv_count;
    }

    double covariance[3][3] = {{0.0, 0.0, 0.0}, {0.0, 0.0, 0.0}, {0.0, 0.0, 0.0}};
    for (size_t point = 0; point < point_count; ++point) {
        const double value[3] = {
            verts[point * 3] - center[0],
            verts[point * 3 + 1] - center[1],
            verts[point * 3 + 2] - center[2]
        };
        for (int row = 0; row < 3; ++row) {
            for (int col = row; col < 3; ++col) {
                covariance[row][col] += value[row] * value[col];
            }
        }
    }
    for (int row = 0; row < 3; ++row) {
        for (int col = row; col < 3; ++col) {
            covariance[row][col] *= inv_count;
            covariance[col][row] = covariance[row][col];
        }
    }

    double eigenvectors[3][3];
    jacobi_eigen_3x3(covariance, eigenvectors);
    int order[3] = {0, 1, 2};
    std::sort(order, order + 3, [&](int left, int right) {
        return covariance[left][left] > covariance[right][right];
    });

    double min_projection[3] = {
        std::numeric_limits<double>::max(),
        std::numeric_limits<double>::max(),
        std::numeric_limits<double>::max()
    };
    double max_projection[3] = {
        -std::numeric_limits<double>::max(),
        -std::numeric_limits<double>::max(),
        -std::numeric_limits<double>::max()
    };
    for (size_t point = 0; point < point_count; ++point) {
        const double value[3] = {
            verts[point * 3] - center[0],
            verts[point * 3 + 1] - center[1],
            verts[point * 3 + 2] - center[2]
        };
        for (int rank = 0; rank < 3; ++rank) {
            const int axis = order[rank];
            const double projection =
                value[0] * eigenvectors[0][axis] +
                value[1] * eigenvectors[1][axis] +
                value[2] * eigenvectors[2][axis];
            min_projection[rank] = std::min(min_projection[rank], projection);
            max_projection[rank] = std::max(max_projection[rank], projection);
        }
    }

    double extent_diag_sq = 0.0;
    double midpoint_offset_sq = 0.0;
    for (int rank = 0; rank < 3; ++rank) {
        const double extent = std::max(max_projection[rank] - min_projection[rank], 0.0);
        const double midpoint = (max_projection[rank] + min_projection[rank]) * 0.5;
        metrics.dimensions[static_cast<size_t>(rank)] = extent;
        extent_diag_sq += extent * extent;
        midpoint_offset_sq += midpoint * midpoint;
    }

    const double largest_variance = std::max(covariance[order[0]][order[0]], 0.0);
    const double secondary_variance = std::max(covariance[order[1]][order[1]], 0.0);
    const double variance_floor = std::max(largest_variance * 1e-12, 1e-300);
    metrics.elongation = std::sqrt(largest_variance / std::max(secondary_variance, variance_floor));

    const double extent_diag = std::sqrt(std::max(extent_diag_sq, 1e-300));
    metrics.symmetry_score = 4.0 * std::sqrt(midpoint_offset_sq) / extent_diag;
    metrics.center = {center[0], center[1], center[2]};
    return metrics;
}

static MeshMetrics py_analyze_mesh_shape_v2(const py::object& verts_obj) {
    DoubleBufferView verts(verts_obj);
    py::gil_scoped_release release;
    return analyze_mesh_shape_v2_raw(verts.data, verts.size);
}

// ============================================================================
// 6. PYTHON MODULE REGISTRATION
// ============================================================================

PYBIND11_MODULE(bg_math_core, m) {
    m.doc() = "Optimized High-performance C++ math utilities for Bake Master";

    m.def(
        "calculate_bidirectional_avg_distance",
        &py_calculate_bidirectional_avg_distance,
        "Symmetric average nearest-neighbor distance"
    );

    py::class_<MeshMetrics>(m, "MeshMetrics")
        .def_readonly("elongation", &MeshMetrics::elongation)
        .def_readonly("symmetry_score", &MeshMetrics::symmetry_score)
        .def_readonly("dimensions", &MeshMetrics::dimensions)
        .def_readonly("center", &MeshMetrics::center);

    py::class_<PointCloudIndex>(m, "PointCloudIndex")
        .def(
            py::init<const py::object&>(),
            py::arg("target_vertices")
        )
        .def(
            "average_distance",
            &PointCloudIndex::average_distance,
            py::arg("source_vertices"),
            "Calculate average source-to-target distance using the cached KD-tree"
        )
        .def(
            "min_distance",
            &PointCloudIndex::min_distance,
            py::arg("source_vertices"),
            "Calculate minimum source-to-target distance using the cached KD-tree"
        )
        .def(
            "coverage_stats",
            &PointCloudIndex::coverage_stats,
            py::arg("source_vertices"),
            py::arg("tolerance"),
            "Calculate nearest-point coverage and average distance using the cached KD-tree"
        )
        .def_property_readonly(
            "target_point_count",
            &PointCloudIndex::target_point_count
        );

    m.def("calculate_avg_distance", &py_calculate_avg_distance, "Calculate average distance between two vertex clouds (Multi-threaded)");
    m.def("calculate_min_distance", &py_calculate_min_distance, "Calculate absolute minimum distance between two vertex clouds");
    m.def(
        "calculate_coverage_stats",
        &py_calculate_coverage_stats,
        "Calculate nearest-point coverage and average distance for sampled point clouds"
    );

    m.def("check_mesh_collision", &py_check_mesh_collision, "Fast spatial hash-based collision detection between vertex clouds");
    m.def("are_symmetric", &py_are_symmetric, py::arg("verts_a"), py::arg("verts_b"), py::arg("tolerance") = 0.01, "Check mirrored point-cloud symmetry across the best world axis");
    m.def("resolve_hp_collision", &py_resolve_hp_collision, "Resolve high-poly to low-poly candidate assignment collisions");
    m.def("calculate_vertex_owner_scores", &py_calculate_vertex_owner_scores, "Calculate LP/HP nearest-vertex ownership scores for candidate pairs");

    m.def("calculate_surface_match", &py_calculate_surface_match, "BVH-accelerated directional point-to-triangle coverage for bounded surface proxies");
    m.def("analyze_mesh_shape_v2", &py_analyze_mesh_shape_v2, "Rotation/scale-normalized PCA shape metrics with plate-safe elongation");
    m.def("analyze_mesh_shape", &py_analyze_mesh_shape, "Analyze mesh elongation and symmetry using PCA principles");
    m.def("generate_fingerprint_data", &py_generate_fingerprint_data, "Generate a geometric string fingerprint for a mesh");
}
