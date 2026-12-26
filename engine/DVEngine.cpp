// DVEngine.cpp : owns the DV pipeline, its state machine and worker thread

#include "DShowBase.h"
#include "DVEngine.h"

#include "AviSource.h"
#include "AviWriter.h"
#include "CaptureGuards.h"
#include "ComApartment.h"
#include "DShowError.h"
#include "DVDevice.h"
#include "DVTimecode.h"
#include "Monitor.h"
#include "TimeFormat.h"

#include <filesystem>
#include <fstream>
#include <new>

namespace {

// 30 seconds of PAL video, about 110 MB: a slow disk, or a file that takes long
// to close, must not cost frames. If there is no such block of memory (32-bit
// Windows), capture makes do with kQueueFrames.
constexpr std::size_t kCaptureQueueFrames = 750;
constexpr std::size_t kQueueFrames = 100;
// With more than this waiting, writing goes before showing the picture.
constexpr std::size_t kPreviewMaxLoad = 50;
// How long the capture loop waits for a frame before checking the signal watch.
constexpr std::chrono::milliseconds kSignalPoll{250};
// Free space is checked about once a second of video.
constexpr int kDiskCheckFrames = 25;

// Free bytes available to this user where a capture with this base name goes,
// or nullopt if that can't be found out (the capture then just carries on).
std::optional<std::uint64_t> FreeDiskBytes(const std::wstring& fileBase)
{
	std::wstring dir = windv::CaptureDirectory(fileBase);
	if (dir.empty()) {
		dir = L".";
	}
	ULARGE_INTEGER freeBytes{};
	if (!GetDiskFreeSpaceExW(dir.c_str(), &freeBytes, nullptr, nullptr)) {
		return std::nullopt;
	}
	return freeBytes.QuadPart;
}

// Makes the folder a capture with this base name goes to, if it isn't there yet.
void CreateCaptureDirectory(const std::wstring& fileBase)
{
	std::wstring dir = windv::CaptureDirectory(fileBase);
	while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/')) {
		dir.pop_back();
	}
	if (dir.size() <= 3) {
		return; // the current folder, or the root of a drive
	}
	std::error_code error;
	std::filesystem::create_directories(dir, error);
	if (error) {
		throw DShowError(L"Can't create the folder " + dir, HRESULT_FROM_WIN32(static_cast<DWORD>(error.value())));
	}
}

std::unique_ptr<windv::FrameQueue> MakeCaptureQueue(std::size_t frameSize)
{
	try {
		return std::make_unique<windv::FrameQueue>(kCaptureQueueFrames, frameSize);
	} catch (const std::bad_alloc&) {
		return std::make_unique<windv::FrameQueue>(kQueueFrames, frameSize);
	}
}

} // namespace

DVEngine::DVEngine(DVEngineEvents* events) : m_events(events)
{}

DVEngine::~DVEngine()
{
	Destroy();
}

void DVEngine::ResizePreview()
{
	if (m_monitor) {
		m_monitor->Resize();
	}
}

std::size_t DVEngine::GetQueueLoad() const
{
	return m_queue ? m_queue->Load() : 0;
}

std::size_t DVEngine::GetQueueCapacity() const
{
	return m_queue ? m_queue->Capacity() : 0;
}

std::wstring DVEngine::TakeError()
{
	std::scoped_lock lock(m_mutex);
	return std::exchange(m_error, {});
}

void DVEngine::ReportError(const std::wstring& message)
{
	{
		std::scoped_lock lock(m_mutex);
		if (!m_error.empty()) {
			return; // keep the first error; later ones are usually consequences
		}
		m_error = message;
	}
	if (m_events) {
		m_events->OnError();
	}
}

void DVEngine::NotifyTimeChange(std::time_t dvTime)
{
	m_dvTime = dvTime;
	if (m_events) {
		m_events->OnDVTimeChanged();
	}
}

void DVEngine::Destroy()
{
	if (m_state == Capturing) {
		m_captureUntil = m_framesReceived.load(); // still write what is in the queue
	}
	m_state = Idle;

	// Wake everything that might be blocked on the queue or a source, then join.
	if (m_queue) {
		m_queue->Close();
	}
	if (m_aviJoiner) {
		m_aviJoiner->Stop();
	}
	if (m_dvInput) {
		m_dvInput->Stop();
	}
	if (m_thread.joinable()) {
		m_thread.request_stop();
		m_thread.join();
	}

	m_aviJoiner.reset();
	if (m_dvInput) {
		if (m_DVctrl) {
			m_dvInput->CtrlStop();
		}
		m_dvInput.reset();
	}
	m_aviWriter.reset();
	if (m_dvOutput) {
		if (m_DVctrl) {
			m_dvOutput->CtrlStop();
		}
		m_dvOutput.reset();
	}
	m_monitor.reset();
	m_queue.reset();

	m_dropped = 0;
	m_missing = 0;
	m_gaps = 0;
	m_repairable = 0;
	m_repairStretch = 0;
	m_repairStretches = 0;
	m_captureUntil = 0;
	m_counter = -1;
	m_time = -1;
	m_captureTime = 0;
	m_framesReceived = 0;
	m_stopReason = StopReason::None;
}

void DVEngine::HandleFrame(REFERENCE_TIME duration, std::span<const BYTE> frame)
{
	++m_framesReceived;
	try {
		m_queue->Put(duration, frame);
	} catch (const std::length_error&) {
		ReportError(L"Received a DV frame larger than expected");
		m_queue->Close();
	}
}

void DVEngine::EndOfStream()
{
	m_queue->Close();
}

void DVEngine::SourceError(const std::wstring& message)
{
	ReportError(message);
	m_queue->Close();
}

// The preview is optional: without a working DV decoder, capture and record
// still run, just without a picture.
void DVEngine::CreateMonitor(const CMediaType& type)
{
	if (!m_previewWnd) {
		return;
	}
	try {
		m_monitor = std::make_unique<CMonitor>(m_previewWnd, type);
	} catch (const DShowError& e) {
		OutputDebugStringW((L"Preview disabled: " + e.Message() + L"\n").c_str());
		m_monitor.reset();
	}
}

void DVEngine::StartWorker(void (DVEngine::*worker)(std::stop_token))
{
	m_thread = std::jthread([this, worker](std::stop_token stop) { (this->*worker)(stop); });
}

void DVEngine::BuildCapturing(const std::wstring& device)
{
	Destroy();
	TakeError();

	m_dvInput = std::make_unique<CDVInput>(device);

	CMediaType type;
	m_dvInput->GetMediaType(&type);

	CreateMonitor(type);
	m_queue = MakeCaptureQueue(type.GetSampleSize());

	m_state = CapturePaused;
	m_dvInput->Run(this);
	StartWorker(&DVEngine::CapturingThread);
}

void DVEngine::StopCapturing()
{
	m_captureUntil = m_framesReceived.load();
	State expected = Capturing;
	if (m_state.compare_exchange_strong(expected, CapturePaused)) {
		if (m_DVctrl) {
			m_dvInput->CtrlPause();
		}
		return;
	}
	for (const State running : {Repairing, Rewinding}) {
		expected = running;
		m_state.compare_exchange_strong(expected, CapturePaused);
	}
}

void DVEngine::StartRepair()
{
	if (!m_dvInput || !m_dvInput->CanControl()) {
		throw DShowError(L"WinDV can't run the tape of this device");
	}
	State expected = m_state;
	if ((expected != CapturePaused && expected != Finished) || m_repairable <= 0) {
		throw DShowError(L"There is nothing to repair");
	}
	m_stopReason = StopReason::None;
	m_state.compare_exchange_strong(expected, Repairing);
}

void DVEngine::StartCapturing(const std::wstring& filename, const std::wstring& dtformat, int ndigits,
                              REFERENCE_TIME captureTime, bool fromStart)
{
	if (m_state != CapturePaused) {
		return;
	}
	if (fromStart && !m_dvInput->CanControl()) {
		throw DShowError(L"WinDV can't run the tape of this device");
	}
	CreateCaptureDirectory(filename);
	if (const auto freeBytes = FreeDiskBytes(filename); freeBytes && windv::IsDiskNearlyFull(*freeBytes)) {
		const std::wstring dir = windv::CaptureDirectory(filename);
		throw DShowError(L"Not enough free disk space to capture to " + (dir.empty() ? L"the current folder" : dir) +
		                 L" (" + std::to_wstring(*freeBytes / (1024 * 1024)) + L" MB free; " +
		                 std::to_wstring(windv::kDiskReserveBytes / (1024 * 1024)) + L" MB are kept in reserve)");
	}
	m_stopReason = StopReason::None;
	{
		std::scoped_lock lock(m_mutex);
		m_target = {filename, dtformat, ndigits};
	}
	m_captureTime = captureTime;
	if (fromStart) {
		m_state = Rewinding; // the capture thread goes on from here
		return;
	}
	++m_session;
	m_state = Capturing;
	if (m_DVctrl) {
		m_dvInput->CtrlPlay();
	}
}

void DVEngine::BuildRecording(const std::wstring& filenames, const std::wstring& device)
{
	Destroy();
	TakeError();

	m_aviJoiner = std::make_unique<CAVIJoiner>(filenames);

	CMediaType type;
	m_aviJoiner->GetMediaType(&type);

	CreateMonitor(type);
	m_dvOutput = std::make_unique<CDVOutput>(device, type);
	m_queue = std::make_unique<windv::FrameQueue>(kQueueFrames, type.GetSampleSize());

	m_state = RecordPaused;
	m_aviJoiner->Run(this);
	if (m_DVctrl) {
		m_dvOutput->CtrlRecPause();
	}
	StartWorker(&DVEngine::RecordingThread);
}

void DVEngine::StopRecording()
{
	State expected = Recording;
	if (m_state.compare_exchange_strong(expected, RecordPaused) && m_DVctrl) {
		m_dvOutput->CtrlRecPause();
	}
}

void DVEngine::StartRecording()
{
	m_stopReason = StopReason::None;
	State expected = RecordPaused;
	if (m_state.compare_exchange_strong(expected, Recording) && m_DVctrl) {
		m_dvOutput->CtrlRecord();
	}
}

bool DVEngine::CanControlDeck() const
{
	return (m_dvInput && m_dvInput->CanControl()) || (m_dvOutput && m_dvOutput->CanControl());
}

windv::DeckMode DVEngine::GetDeckMode()
{
	if (m_dvInput) {
		return m_dvInput->Mode();
	}
	if (m_dvOutput) {
		return m_dvOutput->Mode();
	}
	return windv::DeckMode::Unknown;
}

void DVEngine::Transport(windv::DeckCommand command)
{
	if (m_dvInput) {
		m_dvInput->Command(command);
	}
}

void DVEngine::CapturingThread(std::stop_token /*stop*/)
{
	ComApartment com;
	std::wstring error;
	try {
		CaptureLoop();
	} catch (const DShowError& e) {
		error = e.Message();
	} catch (const std::exception& e) {
		error = Widen(e.what());
	}
	if (!error.empty()) {
		ReportError(error); // first, so it is the one that is shown
		// Keep what was captured, and say in the report why it ended.
		const std::wstring reason = L"stopped by an error: " + error;
		try {
			if (m_inCapture) {
				FinishCapture(reason);
			} else if (m_repair) {
				FinishRepair(reason);
			}
		} catch (const std::exception&) {
			WriteReport();
		}
	}
	m_aviWriter.reset();
	m_report.reset();
	m_repair.reset();
	m_rewind.reset();
	m_gapList.clear();
	m_inCapture = false;
	NotifyTimeChange(0);
}

void DVEngine::FinishWriter()
{
	if (auto writer = std::move(m_aviWriter)) {
		const CAVIWriter::Result result = writer->Finish();
		if (m_report) {
			const std::wstring name = result.filename.substr(windv::CaptureDirectory(result.filename).size());
			if (m_repair) {
				m_report->AddRepairFile(name);
			} else {
				m_report->AddFile(name);
			}
			if (!result.problem.empty()) {
				m_report->AddProblem(name + L": " + result.problem);
			}
			WriteReport();
		}
	}
}

void DVEngine::FinishCapture(const std::wstring& reason)
{
	if (m_report) {
		m_report->Finish(std::time(nullptr), reason);
	}
	FinishWriter();
	WriteReport();
	if (m_report && !m_report->Problems().empty()) {
		ReportError(m_report->Problems().front() + L". See " + m_reportFile);
	}
	if (m_everyNth <= 1 && !m_gapList.empty()) {
		m_repairable = windv::TapeRepair(m_gapList, m_frameRate, windv::TapeRepair::Clock::now()).MissingFrames();
	}
	m_inCapture = false;
}

void DVEngine::RepairStep(const std::optional<windv::FrameQueue::Frame>& frame, std::time_t dvTime,
                          const CMediaType& type)
{
	const auto now = windv::TapeRepair::Clock::now();
	if (!m_repair) {
		m_repair.emplace(m_gapList, m_frameRate, now);
		m_repairFrames = m_repair->MissingFrames();
		m_repairStretches = m_repair->StretchCount();
	}

	std::optional<long> position;
	if (frame) {
		position = m_tapeMap.Locate(windv::GetDVTapePosition(frame->data), dvTime);
	}
	const windv::TapeRepair::Step step = m_repair->Frame(position, now);
	m_repairStretch = m_repair->CurrentStretch();

	if (step.keep) {
		if (!m_aviWriter) {
			const auto freeBytes = FreeDiskBytes(m_repairTarget.filename);
			if (freeBytes && windv::IsDiskNearlyFull(*freeBytes)) {
				FinishRepair(L"the disk is almost full");
				FinishOnItsOwn(Repairing, StopReason::DiskFull);
				return;
			}
			m_aviWriter = std::make_unique<CAVIWriter>(m_repairTarget.filename + L".repair", m_repairTarget.dtformat,
			                                           m_repairTarget.ndigits, dvTime, m_type2AVI, type);
		}
		m_aviWriter->HandleFrame(frame->duration, frame->data);
	}
	if (step.close) {
		FinishWriter();
	}
	if (step.request != windv::DeckRequest::None) {
		m_dvInput->Request(step.request);
	}
	if (m_repair->Done()) {
		const bool failed = m_repair->Failed();
		FinishRepair(failed ? L"given up: the camcorder didn't follow, or it took too long" : L"finished");
		FinishOnItsOwn(Repairing, failed ? StopReason::RepairFailed : StopReason::RepairDone);
	}
}

void DVEngine::RewindStep()
{
	const auto now = windv::TapeRewind::Clock::now();
	if (!m_rewind) {
		m_rewind.emplace(now);
		m_nextRewindStep = now;
	}
	if (now < m_nextRewindStep) {
		return; // frames may still arrive, but the deck needn't be asked for each
	}
	m_nextRewindStep = now + kSignalPoll;

	const windv::DeckRequest request = m_rewind->Update(m_dvInput->Mode(), now);
	if (request != windv::DeckRequest::None) {
		m_dvInput->Request(request);
	}
	if (!m_rewind->Done()) {
		return;
	}
	const bool failed = m_rewind->Failed();
	m_rewind.reset();
	if (failed) {
		FinishOnItsOwn(Rewinding, StopReason::RewindFailed);
		return;
	}
	++m_session;
	State expected = Rewinding;
	if (m_state.compare_exchange_strong(expected, Capturing)) {
		m_dvInput->Request(windv::DeckRequest::Play);
	}
}

void DVEngine::FinishRepair(const std::wstring& reason)
{
	if (!m_repair->Done()) {
		m_dvInput->Request(windv::DeckRequest::Stop);
	}
	FinishWriter();

	const long found = m_repairFrames - m_repair->MissingFrames();
	const long gapsBefore = static_cast<long>(m_gapList.size());
	std::vector<windv::TapeMonitor::Gap> remaining = m_repair->Missing();
	for (const windv::TapeMonitor::Gap& gap : m_gapList) {
		if (gap.frames > static_cast<long>(windv::TapeRepair::kMaxGapSeconds) * m_frameRate) {
			remaining.push_back(gap); // too long to be a loss: not tried
		}
	}
	m_gapList = std::move(remaining);
	m_repair.reset();
	m_missing -= found;
	if (m_missing <= 0) {
		m_dropped = 0; // they were the same frames
	}
	m_gaps = m_missing > 0 ? (std::max)(m_gaps - gapsBefore + static_cast<long>(m_gapList.size()), 1L) : 0;
	m_repairable = m_repairFrames - found;

	std::vector<windv::TapeMonitor::Gap> stillMissing = m_gapList;
	for (windv::TapeMonitor::Gap& gap : stillMissing) {
		gap.position = m_tapeMap.ToTape(gap.position);
	}
	if (m_report) {
		m_report->FinishRepair(found, std::move(stillMissing), reason);
	}
	WriteReport();
}

// The report is a service: if it can't be written, capture carries on.
void DVEngine::WriteReport()
{
	if (!m_report) {
		return;
	}
	std::string text = "\xEF\xBB\xBF"; // so Notepad reads it as UTF-8
	for (const char c : Narrow(m_report->Text())) {
		if (c == '\n') {
			text += '\r';
		}
		text += c;
	}
	std::ofstream file(std::filesystem::path(m_reportFile), std::ios::binary | std::ios::trunc);
	file.write(text.data(), static_cast<std::streamsize>(text.size()));
}

void DVEngine::FinishOnItsOwn(State from, StopReason reason)
{
	// The reason goes first, so whoever sees Finished also sees why.
	m_stopReason = reason;
	State expected = from;
	if (!m_state.compare_exchange_strong(expected, Finished)) {
		m_stopReason = StopReason::None;
	}
}

void DVEngine::CaptureLoop()
{
	CMediaType type;
	m_dvInput->GetMediaType(&type);

	long counter = 0;
	long taken = 0; // frames taken from the queue, to compare with m_framesReceived
	long dropped = 0;
	std::time_t dvTime = 0, lastValidDVTime = 0;
	m_counter = 0;
	m_time = 0;

	// Per capture (each REC): the watches that end it, and the folder whose free
	// space is checked about once a second.
	long session = 0;
	windv::SignalWatch signal;
	windv::TapeMonitor tape;
	std::wstring captureFile;
	int framesSinceDiskCheck = 0;

	const auto stopItself = [&](StopReason reason, const wchar_t* text) {
		FinishCapture(text);
		FinishOnItsOwn(Capturing, reason);
	};

	for (;;) {
		// Wake up regularly even without frames, to notice the signal is gone.
		const auto frame = m_queue->GetFor(kSignalPoll);
		const auto now = windv::SignalWatch::Clock::now();
		if (frame) {
			++taken;
		}

		// In this order: REC raises the session number before it sets the state.
		const State state = m_state;
		const long currentSession = m_session;
		// After a stop, what was received before it is still written.
		const bool draining = m_inCapture && state != Finished && frame && taken <= m_captureUntil;
		const bool capturing = state == Capturing || draining;

		if (m_inCapture && (!capturing || session != currentSession)) {
			FinishCapture(L"stopped by hand");
		}
		if (m_repair && state != Repairing) {
			FinishRepair(L"stopped by hand");
		}
		if (state == Rewinding) {
			RewindStep();
		} else if (m_rewind) {
			m_rewind.reset();
			m_dvInput->Request(windv::DeckRequest::Stop);
		}
		if (state == Idle && !draining) {
			break;
		}
		if (capturing && !m_inCapture) {
			m_inCapture = true;
			session = currentSession;
			signal = windv::SignalWatch(std::chrono::seconds((std::max)(m_signalLossSeconds.load(), 0)));
			tape = {};
			m_tapeMap = {};
			m_gapList.clear();
			m_repairable = 0;
			framesSinceDiskCheck = kDiskCheckFrames; // check straight away
			dropped = m_dvInput->GetDroppedFrames();
			m_dropped = 0;
			m_missing = 0;
			m_gaps = 0;
			m_counter = 0;
			m_time = 0;
			{
				std::scoped_lock lock(m_mutex);
				captureFile = m_target.filename;
				m_repairTarget = m_target;
			}
			const std::time_t started = std::time(nullptr);
			m_report.emplace(started);
			m_reportFile = captureFile + L".report." + windv::FormatTime(L"%y-%m-%d_%H-%M-%S", started) + L".txt";
		}

		if (!frame) {
			if (m_queue->IsClosed()) {
				break;
			}
			if (m_inCapture && signal.Lost(now)) {
				stopItself(StopReason::SignalLost, L"no signal from the camcorder");
			} else if (state == Repairing) {
				RepairStep(frame, 0, type);
			}
			continue;
		}

		// Track the camcorder's recording timestamp; a jump means a new scene.
		const std::time_t newDVTime = windv::GetDVRecordingTime(frame->data).value_or(0);
		std::time_t deltaDVTime = 0;
		if (newDVTime != dvTime) {
			if (newDVTime > 0) {
				if (lastValidDVTime > 0) {
					deltaDVTime =
					    newDVTime > lastValidDVTime ? newDVTime - lastValidDVTime : lastValidDVTime - newDVTime;
				}
				lastValidDVTime = newDVTime;
			}
			dvTime = newDVTime;
			NotifyTimeChange(dvTime);
		}

		// Only preview while the queue is draining comfortably.
		if (m_monitor && m_queue->Load() < kPreviewMaxLoad) {
			m_monitor->SetVolume(m_previewVolume, m_previewMuted);
			m_monitor->HandleFrame(frame->duration, frame->data);
		}

		if (state == Repairing) {
			RepairStep(frame, newDVTime, type);
			continue;
		}
		if (!m_inCapture) {
			if (state != Finished) {
				m_counter = 0;
				m_time = 0;
				m_fileFrameCount = -1;
			}
			continue;
		}
		signal.Frame(now);

		if (++framesSinceDiskCheck >= kDiskCheckFrames) {
			framesSinceDiskCheck = 0;
			// Stop while there is still room to finish the file properly.
			if (const auto freeBytes = FreeDiskBytes(captureFile); freeBytes && windv::IsDiskNearlyFull(*freeBytes)) {
				stopItself(StopReason::DiskFull, L"the disk is almost full");
				continue;
			}
		}

		const int threshold = m_discontinuityThreshold;
		if (m_aviWriter && (m_fileFrameCount >= m_maxAVIFrames || (threshold > 0 && deltaDVTime > threshold))) {
			FinishWriter();
		}
		if (!m_aviWriter) {
			CaptureTarget target;
			{
				std::scoped_lock lock(m_mutex);
				target = m_target;
			}
			m_aviWriter = std::make_unique<CAVIWriter>(target.filename, target.dtformat, target.ndigits, dvTime,
			                                           m_type2AVI, type);
			m_fileFrameCount = 0;
			counter = 0;
		}
		if (counter % (std::max)(m_everyNth.load(), 1) == 0) {
			m_aviWriter->HandleFrame(frame->duration, frame->data);
			++m_fileFrameCount;
		}
		if (dvTime > 0 && m_aviWriter->m_dvTime <= 0) {
			m_aviWriter->m_dvTime = dvTime;
		}
		++counter;
		++m_counter;
		m_time += frame->duration;

		const int frameRate = windv::DVFrameRate(frame->data.size());
		const auto position = windv::GetDVTapePosition(frame->data);
		const auto gap = tape.Frame(position);
		m_frameRate = frameRate;
		if (position && tape.IsSettled()) {
			m_tapeMap.Add(tape.Restarts(), *position, dvTime);
		}
		if (gap) {
			m_report->AddGap(*gap, frameRate, dvTime);
			m_gapList.push_back({m_tapeMap.Unique(gap->position), gap->frames});
			m_missing = tape.MissingFrames();
			m_gaps = tape.GapCount();
		}
		m_dropped = m_dvInput->GetDroppedFrames() - dropped;
		m_report->SetTotals(m_counter, m_dropped, frameRate);

		const REFERENCE_TIME captureTime = m_captureTime;
		if (captureTime && m_time >= captureTime) {
			m_captureTime = 0;
			stopItself(StopReason::Duration, L"captured the requested length");
		} else if (tape.Ended(m_signalLossSeconds, frameRate)) {
			stopItself(StopReason::TapeStopped, L"the tape stopped or is blank");
		}
	}

	if (m_inCapture) {
		FinishCapture(L"stopped by hand");
	}
	if (m_repair) {
		FinishRepair(L"stopped by hand");
	}
}

void DVEngine::RecordingThread(std::stop_token /*stop*/)
{
	ComApartment com;
	NotifyTimeChange(0);
	try {
		RecordLoop();
	} catch (const DShowError& e) {
		ReportError(e.Message());
	} catch (const std::exception& e) {
		ReportError(Widen(e.what()));
	}
	NotifyTimeChange(0);
}

void DVEngine::RecordLoop()
{
	auto frame = m_queue->Get();
	if (!frame) {
		return;
	}

	m_counter = 0;
	m_time = 0;
	std::time_t dvTime = 0;
	// While paused or finished the current frame is sent again and again, which
	// keeps a still picture on the DV output. The output queue paces the loop.
	while (m_state != Idle) {
		const std::time_t newDVTime = windv::GetDVRecordingTime(frame->data).value_or(0);
		if (newDVTime != dvTime) {
			dvTime = newDVTime;
			NotifyTimeChange(dvTime);
		}
		if (m_monitor && m_recordPreview && (m_queue->IsClosed() || m_queue->Load() > m_queue->Capacity() / 2)) {
			m_monitor->SetVolume(m_previewVolume, m_previewMuted);
			m_monitor->HandleFrame(frame->duration, frame->data);
		}

		m_dvOutput->HandleFrame(frame->duration, frame->data);

		if (m_state == Recording) {
			++m_counter;
			m_time += frame->duration;
			if (auto next = m_queue->Get()) {
				frame = next;
			} else {
				FinishOnItsOwn(Recording, StopReason::EndOfFiles);
			}
		}
	}
}
