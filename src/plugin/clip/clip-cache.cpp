#include "plugin/clip/clip-cache.hpp"

#include "core/clip.hpp"

#include <obs.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <map>
#include <thread>
#include <vector>

namespace pm::clip {

namespace {

std::atomic<size_t> gReserved{0};
std::atomic<int> gWorkers{0};

// Frames behind the playhead kept in window mode (a jitter back must not
// stall).
constexpr int kBehindFrames = 3;
// The fewest frames decoded ahead in window mode.
constexpr int kMinAheadFrames = 6;
// The render rate assumed when skipping frames at high speed.
constexpr double kRenderRate = 60.0;
// Further ahead than this, a long-GOP decoder seeks instead of decoding
// its way there. Intra-only ones seek past a few frames.
constexpr double kLongGopSeekSeconds = 1.0;
constexpr int kIntraSeekFrames = 4;
// The whole-loop estimate allows frames this much over the first one.
constexpr double kEstimateMargin = 1.05;
// frameAt falls back to a frame this close before the time asked for.
constexpr double kStaleSeconds = 0.5;

bool reserve(size_t bytes)
{
	size_t used = gReserved.load();
	do {
		if (used + bytes > FrameCache::kGlobalBudget) {
			return false;
		}
	} while (!gReserved.compare_exchange_weak(used, used + bytes));
	return true;
}

} // namespace

// The decoding thread and everything it shares with the render thread. It
// owns itself while running (the thread holds a reference), so a closed
// cache can drop it at once.
class FrameCache::Worker : public std::enable_shared_from_this<Worker> {
public:
	explicit Worker(Config config) : config_(std::move(config)) { status_.phase = Phase::Opening; }
	~Worker() { gReserved -= reserved_; }

	void start()
	{
		++gWorkers;
		std::thread([self = shared_from_this()]() mutable {
			self->run();
			// Frees the frames here if the cache let go already, before
			// the module may unload.
			self.reset();
			--gWorkers;
		}).detach();
	}

	void stop()
	{
		{
			std::lock_guard lock(mutex_);
			stop_ = true;
		}
		wake_.notify_all();
	}

	void setPlayhead(double time, double speed)
	{
		{
			std::lock_guard lock(mutex_);
			if (time == playhead_ && speed == speed_) {
				return;
			}
			playhead_ = time;
			speed_ = speed;
			moved_ = true;
		}
		wake_.notify_one();
	}

	FramePtr frameAt(double time) const
	{
		std::lock_guard lock(mutex_);
		auto it = frames_.upper_bound(time + 1e-6);
		if (it == frames_.begin()) {
			return nullptr;
		}
		const FramePtr &frame = std::prev(it)->second;
		if (frame->covers(time) || time >= tail_ || time - frame->end() < kStaleSeconds) {
			return frame;
		}
		return nullptr;
	}

	Status status() const
	{
		std::lock_guard lock(mutex_);
		return status_;
	}

private:
	struct Range {
		double start;
		double end;
	};

	void run();
	void fail(const std::string &error);
	bool covered(double time) const; // the rest with mutex_ held
	bool nextWanted(double &wanted);
	std::vector<Range> keepRanges() const;
	void insert(const FramePtr &frame);
	void evict();

	const Config config_;

	mutable std::mutex mutex_;
	std::condition_variable wake_;
	bool stop_ = false;
	bool moved_ = false;
	std::map<double, FramePtr> frames_;
	size_t bytes_ = 0;
	Status status_;
	double playhead_ = 0.0;
	double speed_ = 1.0;
	// The loop in media seconds and the frame length, once open.
	double start_ = 0.0;
	double end_ = 0.0;
	double frameTime_ = 1.0 / 30.0;
	double tail_ = 1e300; // times from here on have no frame of their own
	std::vector<Range> pins_;
	size_t wholeCursor_ = 0; // whole loop: the frames before this one are held
	size_t reserved_ = 0;    // bytes taken from the global budget
};

void FrameCache::Worker::fail(const std::string &error)
{
	blog(LOG_WARNING, "[obs-vj] clip: %s: %s", config_.path.c_str(), error.c_str());
	std::lock_guard lock(mutex_);
	status_.phase = Phase::Failed;
	status_.error = error;
}

bool FrameCache::Worker::covered(double time) const
{
	if (time >= tail_) {
		return true;
	}
	auto it = frames_.upper_bound(time + 1e-6);
	return it != frames_.begin() && std::prev(it)->second->covers(time);
}

bool FrameCache::Worker::nextWanted(double &wanted)
{
	// The window ahead of the playhead first, sampled at the frames the
	// render will ask for.
	const double speed = std::abs(speed_);
	const double step = std::max(frameTime_, speed / kRenderRate);
	const double ahead = std::max(kMinAheadFrames * frameTime_, speed * kAheadSeconds);
	const double from = playhead_ >= start_ && playhead_ < end_ ? playhead_ : start_;
	for (double x = 0.0; x <= ahead; x += step) {
		const double t = wrap(from + x, start_, end_);
		if (!covered(t)) {
			wanted = t;
			return true;
		}
	}
	// Then what wrapping and relaunching jump to.
	for (const Range &pin : pins_) {
		for (double t = pin.start + 0.5 * frameTime_; t < pin.end; t += frameTime_) {
			if (!covered(t)) {
				wanted = t;
				return true;
			}
		}
	}
	// Then the rest of the loop, in order.
	if (status_.whole) {
		for (; wholeCursor_ < status_.loopFrames; ++wholeCursor_) {
			const double t = start_ + ((double)wholeCursor_ + 0.5) * frameTime_;
			if (t >= end_) {
				break;
			}
			if (!covered(t)) {
				wanted = t;
				return true;
			}
		}
	}
	return false;
}

std::vector<FrameCache::Worker::Range> FrameCache::Worker::keepRanges() const
{
	std::vector<Range> ranges = pins_;
	const double ahead = std::max(kMinAheadFrames * frameTime_, std::abs(speed_) * kAheadSeconds);
	const double length = ahead + kBehindFrames * frameTime_;
	if (length >= end_ - start_) {
		ranges.push_back({start_, end_});
		return ranges;
	}
	const double from = wrap(playhead_ - kBehindFrames * frameTime_, start_, end_);
	if (from + length <= end_) {
		ranges.push_back({from, from + length});
	} else {
		ranges.push_back({from, end_});
		ranges.push_back({start_, start_ + (from + length - end_)});
	}
	return ranges;
}

void FrameCache::Worker::insert(const FramePtr &frame)
{
	auto it = frames_.find(frame->time);
	if (it != frames_.end()) {
		bytes_ -= it->second->bytes;
		it->second = frame;
	} else {
		frames_.emplace(frame->time, frame);
	}
	bytes_ += frame->bytes;
	status_.bytes = bytes_;
	status_.frames = frames_.size();
}

void FrameCache::Worker::evict()
{
	if (status_.whole && bytes_ <= reserved_) {
		return;
	}
	if (status_.whole) {
		// The estimate was short (frames vary in size): fall back.
		blog(LOG_INFO, "[obs-vj] clip: %s needs more than its %zu MB estimate; streaming instead",
		     config_.path.c_str(), reserved_ >> 20);
		status_.whole = false;
		gReserved -= reserved_;
		reserved_ = 0;
	}
	const std::vector<Range> keep = keepRanges();
	for (auto it = frames_.begin(); it != frames_.end();) {
		const DecodedFrame &f = *it->second;
		const bool kept = std::any_of(keep.begin(), keep.end(), [&](const Range &r) {
			return f.end() > r.start + 1e-6 && f.time < r.end - 1e-6;
		});
		if (kept) {
			++it;
		} else {
			bytes_ -= f.bytes;
			it = frames_.erase(it);
		}
	}
	status_.bytes = bytes_;
	status_.frames = frames_.size();
}

void FrameCache::Worker::run()
{
	Decoder decoder;
	std::string error;
	if (!decoder.open(config_.path, error, config_.compressed)) {
		fail(error);
		return;
	}
	const MediaInfo info = decoder.info();

	// The loop, as the playhead sees it.
	Settings loop;
	loop.loopStart = config_.loopStart;
	loop.loopEnd = config_.loopEnd;
	double start = 0.0, end = info.duration;
	if (!loopRange(loop, info.duration, start, end)) {
		start = 0.0;
		end = std::max(info.duration, 1.0 / info.frameRate);
	}
	const double frameTime = 1.0 / info.frameRate;

	decoder.seek(start);
	FramePtr first = decoder.next(start);
	if (!first) {
		fail("no frames in the loop");
		return;
	}
	const auto loopFrames = (size_t)std::max(1.0, std::ceil((end - start) / frameTime - 1e-6));
	const auto needed = (size_t)((double)first->bytes * (double)loopFrames * kEstimateMargin);
	const bool whole = needed <= config_.limitBytes && reserve(needed);

	{
		std::lock_guard lock(mutex_);
		start_ = start;
		end_ = end;
		frameTime_ = frameTime;
		reserved_ = whole ? needed : 0;
		const double downbeat = config_.downbeat >= start && config_.downbeat < end ? config_.downbeat : start;
		pins_.push_back({start, std::min(end, start + kPinnedSeconds)});
		if (downbeat > start) {
			pins_.push_back({downbeat, std::min(end, downbeat + kPinnedSeconds)});
		}
		status_.phase = Phase::Ready;
		status_.info = info;
		status_.whole = whole;
		status_.neededBytes = needed;
		status_.loopFrames = loopFrames;
		insert(first);
	}
	blog(LOG_INFO,
	     "[obs-vj] clip: %s: %s %s %dx%d %.3f fps, %.3f s, loop %.3f-%.3f s (%zu frames, "
	     "%zu MB %s): %s",
	     config_.path.c_str(), info.codec.c_str(), info.pixelFormat.c_str(), info.width, info.height,
	     info.frameRate, info.duration, start, end, loopFrames, needed >> 20,
	     info.compressed ? "of compressed textures" : "decoded",
	     whole ? "caching the whole loop" : "streaming a window around the playhead");

	const double seekAhead = info.intraOnly ? kIntraSeekFrames * frameTime : kLongGopSeekSeconds;
	for (;;) {
		double wanted = 0.0;
		{
			std::unique_lock lock(mutex_);
			if (stop_) {
				return;
			}
			moved_ = false;
			if (!nextWanted(wanted)) {
				wake_.wait_for(lock, std::chrono::milliseconds(100), [this] { return stop_ || moved_; });
				continue;
			}
		}

		const double position = decoder.position();
		if (decoder.eof() || wanted < position - 1e-6 || wanted > position + seekAhead) {
			decoder.seek(wanted);
		}
		FramePtr frame = decoder.next(wanted);
		std::lock_guard lock(mutex_);
		if (!frame) {
			// Past the last frame (the media ends before its stated
			// duration): times from here show the last frame.
			tail_ = std::min(tail_, std::max(start_ + frameTime_, wanted));
			continue;
		}
		insert(frame);
		evict();
	}
}

// --- FrameCache --------------------------------------------------------------

FrameCache::~FrameCache()
{
	close();
}

std::shared_ptr<FrameCache::Worker> FrameCache::current() const
{
	std::lock_guard lock(mutex_);
	return worker_;
}

void FrameCache::open(const Config &config)
{
	auto worker = config.path.empty() ? nullptr : std::make_shared<Worker>(config);
	std::shared_ptr<Worker> old;
	{
		std::lock_guard lock(mutex_);
		old = std::move(worker_);
		worker_ = worker;
		config_ = config;
	}
	if (old) {
		old->stop();
	}
	if (worker) {
		worker->start();
	}
}

void FrameCache::close()
{
	std::shared_ptr<Worker> old;
	{
		std::lock_guard lock(mutex_);
		old = std::move(worker_);
		config_ = {};
	}
	if (old) {
		old->stop();
	}
}

bool FrameCache::isOpen() const
{
	return current() != nullptr;
}

FrameCache::Config FrameCache::config() const
{
	std::lock_guard lock(mutex_);
	return config_;
}

void FrameCache::setPlayhead(double time, double speed)
{
	if (auto worker = current()) {
		worker->setPlayhead(time, speed);
	}
}

FramePtr FrameCache::frameAt(double time) const
{
	auto worker = current();
	return worker ? worker->frameAt(time) : nullptr;
}

FrameCache::Status FrameCache::status() const
{
	auto worker = current();
	return worker ? worker->status() : Status{};
}

size_t FrameCache::budgetUsed()
{
	return gReserved.load();
}

void FrameCache::waitForWorkers(int timeoutMs)
{
	for (int waited = 0; gWorkers.load() > 0 && waited < timeoutMs; waited += 10) {
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
}

} // namespace pm::clip
