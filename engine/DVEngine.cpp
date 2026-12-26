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
#include <thread>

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
// A frame is offered to this many new files before the capture ends; the queue
// holds what arrives in the meantime.
constexpr int kWriteTries = 5;
constexpr long kMaxWriteFailures = 10;
// What may not have reached the disk when writing fails.
constexpr int kDoubtfulSeconds = 2;
// How long other threads get to let go of a device before it is opened again.
constexpr std::chrono::seconds kReleaseTime{2};
// How long the device may take to accept the last frames when recording to tape.
constexpr DWORD kOutputPatienceMs = 5000;
// The tape has moved this long after a pause: it plays again.
constexpr int kPlayingAgainSeconds = 5;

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

std::shared_ptr<CDVInput> DVEngine::Input() const
{
	std::scoped_lock lock(m_inputMutex);
	return m_dvInput;
}

void DVEngine::SetInput(std::shared_ptr<CDVInput> input)
{
	{
		std::scoped_lock lock(m_inputMutex);
		m_dvInput.swap(input);
	}
	// The old one, if any, is released here, outside the lock.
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

std::wstring DVEngine::GetFileProblem()
{
	std::scoped_lock lock(m_mutex);
	return m_fileProblem;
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
	if (const auto input = Input()) {
		input->Stop();
	}
	if (m_thread.joinable()) {
		m_thread.request_stop();
		// A camcorder that takes no more video would keep the worker waiting for ever.
		if (m_dvOutput && WaitForSingleObject(m_thread.native_handle(), kOutputPatienceMs) == WAIT_TIMEOUT) {
			m_dvOutput->Abort();
		}
		m_thread.join();
	}

	m_aviJoiner.reset();
	if (const auto input = Input(); input && m_DVctrl) {
		input->CtrlStop();
	}
	SetInput(nullptr);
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
	m_resuming = false;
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
	if (m_aviJoiner) { // a camcorder that stops may start again: the capture sees to that
		m_queue->Close();
	}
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

	const auto input = std::make_shared<CDVInput>(device);
	SetInput(input);
	m_inputDevice = device;

	CMediaType type;
	input->GetMediaType(&type);

	CreateMonitor(type);
	m_queue = MakeCaptureQueue(type.GetSampleSize());

	m_state = CapturePaused;
	input->Run(this);
	StartWorker(&DVEngine::CapturingThread);
}

void DVEngine::StopCapturing()
{
	m_captureUntil = m_framesReceived.load();
	State expected = Capturing;
	if (m_state.compare_exchange_strong(expected, CapturePaused)) {
		if (const auto input = Input(); input && m_DVctrl) {
			input->CtrlPause();
		}
		return;
	}
	// Once more Capturing: rewinding may just have turned into it.
	for (const State running : {Repairing, Rewinding, Capturing}) {
		expected = running;
		m_state.compare_exchange_strong(expected, CapturePaused);
	}
}

void DVEngine::StartRepair()
{
	const auto input = Input();
	if (!input || !input->CanControl()) {
		throw DShowError(L"WinDV can't run the tape of this device");
	}
	State expected = m_state;
	if ((expected != CapturePaused && expected != Finished) || m_repairable <= 0) {
		throw DShowError(L"There is nothing to repair");
	}
	m_stopReason = StopReason::None;
	m_repairStretch = 0;
	m_repairStretches = 0;
	m_state.compare_exchange_strong(expected, Repairing);
}

void DVEngine::StartCapturing(const std::wstring& filename, const std::wstring& dtformat, int ndigits,
                              REFERENCE_TIME captureTime, bool fromStart)
{
	if (m_state != CapturePaused) {
		return;
	}
	const auto input = Input();
	if (!input) {
		throw DShowError(L"The camcorder is not connected");
	}
	if (fromStart && !input->CanControl()) {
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
	m_tapeHeld = false;
	if (fromStart) {
		m_state = Rewinding; // the capture thread goes on from here
		return;
	}
	++m_session;
	m_state = Capturing;
	if (m_DVctrl) {
		input->CtrlPlay();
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
	const auto input = Input();
	return (input && input->CanControl()) || (m_dvOutput && m_dvOutput->CanControl());
}

windv::DeckMode DVEngine::GetDeckMode()
{
	if (const auto input = Input()) {
		return input->Mode();
	}
	if (m_dvOutput) {
		return m_dvOutput->Mode();
	}
	return windv::DeckMode::Unknown;
}

void DVEngine::Transport(windv::DeckCommand command)
{
	using windv::DeckCommand;
	if (const auto input = Input()) {
		const bool plays =
		    command == DeckCommand::Play || (command == DeckCommand::Pause && input->Mode() == windv::DeckMode::Paused);
		m_tapeHeld = !plays;
		input->Command(command);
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
				FinishCapture(reason, true);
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
			if (result.failure) {
				m_report->AddProblem(name + L": " + result.failure->Message());
			}
			WriteReport();
		}
		if (result.failure) {
			throw DShowError(*result.failure);
		}
	}
}

void DVEngine::WriteFrame(const windv::FrameQueue::Frame& frame, std::time_t dvTime, const CMediaType& type)
{
	for (int tries = 1;; ++tries) {
		try {
			if (!m_aviWriter) {
				CaptureTarget target;
				{
					std::scoped_lock lock(m_mutex);
					target = m_target;
				}
				m_fileFrameCount = 0;
				m_writerCounter = 0;
				m_aviWriter = std::make_unique<CAVIWriter>(target.filename, target.dtformat, target.ndigits, dvTime,
				                                           m_type2AVI, type);
			}
			if (m_writerCounter % (std::max)(m_everyNth.load(), 1) == 0) {
				m_aviWriter->HandleFrame(frame.duration, frame.data);
				++m_fileFrameCount;
			}
			++m_writerCounter;
			if (dvTime > 0 && m_aviWriter->m_dvTime <= 0) {
				m_aviWriter->m_dvTime = dvTime;
			}
			return;
		} catch (const DShowError& e) {
			if (tries >= kWriteTries || m_state != Capturing) {
				throw;
			}
			const long framesInFile = m_aviWriter ? m_fileFrameCount.load() : 0;
			try {
				FinishWriter();
			} catch (const DShowError&) {
				// The same failure once more.
			}
			RecoverWriter(e.Message(), framesInFile);
		}
		std::this_thread::sleep_for(std::chrono::seconds(tries));
	}
}

void DVEngine::CloseCaptureFile()
{
	const long framesInFile = m_aviWriter ? m_fileFrameCount.load() : 0;
	try {
		FinishWriter();
	} catch (const DShowError& e) {
		RecoverWriter(e.Message(), framesInFile);
	}
}

void DVEngine::RecoverWriter(const std::wstring& message, long framesInFile)
{
	if (++m_writeFailures > kMaxWriteFailures) {
		throw DShowError(message);
	}
	m_report->AddInterruption(std::time(nullptr), message);
	if (m_lastPosition && framesInFile > 0 && m_everyNth <= 1) {
		// Have the repair capture the end of the file again.
		const long last = m_tapeMap.Unique(*m_lastPosition);
		long first = last - (std::min)(framesInFile, static_cast<long>(kDoubtfulSeconds) * m_frameRate) + 1;
		if (!m_gapList.empty()) {
			first = (std::max)(first, m_gapList.back().position + m_gapList.back().frames);
		}
		if (first <= last) {
			AddGap({m_tapeMap.ToTape(first), last - first + 1}, first, m_lastRecordedAt, framesInFile > 0);
		}
	}
	WriteReport();
}

void DVEngine::AddGap(const windv::TapeMonitor::Gap& gap, long position, std::time_t recordedAt, bool inClosedFile)
{
	m_report->AddGap(gap, m_frameRate, recordedAt, inClosedFile);
	m_gapList.push_back({position, gap.frames});
	m_missing += gap.frames;
	++m_gaps;
}

void DVEngine::ResumeStep(bool signal, windv::CaptureResume::Clock::time_point now)
{
	using Action = windv::CaptureResume::Action;
	if (m_tapeHeld || !m_resume.Due(now)) {
		return;
	}
	auto input = Input();
	const Action action = m_resume.Update(input ? input->Mode() : windv::DeckMode::Unknown, signal, now);
	if (action == Action::None) {
		return;
	}
	if (!m_resuming.exchange(true)) {
		m_interruptedAt = std::time(nullptr);
		m_interruptedSince = now;
	}
	if (!signal && !m_resumeCheck) {
		CloseCaptureFile(); // safe on disk, whatever comes next
		m_resumeCheck.emplace(m_lastPosition, m_lastRecordedAt, m_frameRate);
	}

	switch (action) {
	case Action::None:
		break;
	case Action::Play:
		PlayOn();
		break;
	case Action::Restart:
		if (input) {
			try {
				input->Stop();
				input->Run(this);
				PlayOn();
				m_droppedBase = input->GetDroppedFrames() - m_dropped;
			} catch (const DShowError& e) {
				OutputDebugStringW((L"Can't restart: " + e.Message() + L"\n").c_str());
			}
		}
		break;
	case Action::Reconnect:
		input.reset();
		Reconnect();
		break;
	}
}

void DVEngine::PlayOn()
{
	if (m_tapeHeld || m_state != Capturing) {
		return; // stopped or paused by the user while we were busy
	}
	if (const auto input = Input()) {
		input->Request(windv::DeckRequest::Play);
	}
}

void DVEngine::Reconnect()
{
	// The device can be opened only once, so the old connection has to go first;
	// the engine thread may just be asking it for the deck's mode.
	const std::weak_ptr<CDVInput> old = Input();
	SetInput(nullptr);
	const auto until = std::chrono::steady_clock::now() + kReleaseTime;
	while (!old.expired() && std::chrono::steady_clock::now() < until) {
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	try {
		const auto input = std::make_shared<CDVInput>(m_inputDevice);
		SetInput(input);
		input->Run(this);
		PlayOn();
		m_droppedBase = input->GetDroppedFrames() - m_dropped;
		m_resume.Reconnected(true);
	} catch (const DShowError& e) {
		OutputDebugStringW((L"Can't connect again: " + e.Message() + L"\n").c_str());
		m_resume.Reconnected(e.GetCause() != DShowError::Cause::DeviceNotFound);
	}
}

void DVEngine::FinishCapture(const std::wstring& reason, bool failed)
{
	if (m_report) {
		m_report->Finish(std::time(nullptr), reason);
	}
	try {
		FinishWriter();
	} catch (const DShowError& e) {
		OutputDebugStringW((e.Message() + L"\n").c_str()); // the report has it
	}
	WriteReport();
	// Not an error: that would end the connection, and with it the repair or
	// the next capture. After an error, that is the message to show.
	if (!failed && m_report && !m_report->Problems().empty()) {
		{
			std::scoped_lock lock(m_mutex);
			m_fileProblem = m_report->Problems().front() + L". See " + m_reportFile;
		}
		if (m_events) {
			m_events->OnFileProblem();
		}
	}
	if (m_everyNth <= 1 && !m_gapList.empty()) {
		m_repairable = windv::TapeRepair(m_gapList, m_frameRate, windv::TapeRepair::Clock::now()).MissingFrames();
	}
	m_resuming = false;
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
		m_nextRepairPoll = now;
	}

	std::optional<long> position;
	if (frame) {
		position = m_tapeMap.Locate(windv::GetDVTapePosition(frame->data), dvTime);
	}
	std::optional<windv::DeckMode> mode;
	if (m_repair->WantsMode() && now >= m_nextRepairPoll) {
		m_nextRepairPoll = now + kSignalPoll; // frames may still arrive, but needn't all ask the deck
		mode = Input()->Mode();
	}
	const windv::TapeRepair::Step step = m_repair->Frame(position, mode, now);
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
	if (step.restart) {
		// Some camcorders end the video stream when the tape stops.
		try {
			Input()->Stop();
			Input()->Run(this);
		} catch (const DShowError& e) {
			OutputDebugStringW((L"Can't restart: " + e.Message() + L"\n").c_str());
		}
	}
	if (step.request != windv::DeckRequest::None) {
		Input()->Request(step.request);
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

	const windv::DeckRequest request = m_rewind->Update(Input()->Mode(), now);
	if (request != windv::DeckRequest::None) {
		Input()->Request(request);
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
		m_rewound = true;
		Input()->Request(windv::DeckRequest::Play);
	}
}

void DVEngine::FinishRepair(const std::wstring& reason)
{
	if (!m_repair->Done()) {
		Input()->Request(windv::DeckRequest::Stop);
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
	Input()->GetMediaType(&type);

	long taken = 0; // frames taken from the queue, to compare with m_framesReceived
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
	bool fromStart = false;
	int movingWhileHeld = 0; // frames in a row

	const auto stopItself = [&](StopReason reason, const wchar_t* text) {
		FinishCapture(text);
		FinishOnItsOwn(Capturing, reason);
	};
	// After rewinding the tape has to play first. If it won't, don't wait for ever.
	const auto neverPlayed = [&] { return fromStart && !tape.HasMoved() && m_resume.GaveUp(); };
	const wchar_t* const neverPlayedText = L"the camcorder didn't play the tape after rewinding it";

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
			Input()->Request(windv::DeckRequest::Stop);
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
			m_resume = {};
			fromStart = std::exchange(m_rewound, false);
			movingWhileHeld = 0;
			if (fromStart) {
				m_resume.Moving(now);
				m_resume.Postpone(now); // Play has just been pressed: give it time
			}
			m_resumeCheck.reset();
			m_resuming = false;
			m_writeFailures = 0;
			m_lastPosition.reset();
			m_lastRecordedAt = 0;
			m_droppedBase = Input() ? Input()->GetDroppedFrames() : 0;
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
			if (m_inCapture) {
				ResumeStep(false, now);
				if (m_resume.DeviceLost() || (signal.Lost(now) && (m_resume.GaveUp() || m_tapeHeld))) {
					stopItself(StopReason::SignalLost, L"no signal from the camcorder");
				} else if (neverPlayed()) {
					stopItself(StopReason::TapeStopped, neverPlayedText);
				}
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
		const auto position = windv::GetDVTapePosition(frame->data);
		if (m_resumeCheck) {
			const auto verdict = m_resumeCheck->Frame(position, newDVTime);
			if (verdict == windv::ResumeCheck::Verdict::Skip) {
				m_resume.Postpone(now);
				continue;
			}
			m_resumeCheck.reset();
			if (verdict == windv::ResumeCheck::Verdict::Rewound) {
				if (const auto input = Input()) {
					input->Request(windv::DeckRequest::Stop);
				}
				stopItself(StopReason::TapeStopped, L"the tape had gone back to an earlier part");
				continue;
			}
		}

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
			CloseCaptureFile();
		}
		m_frameRate = windv::DVFrameRate(frame->data.size());
		WriteFrame(*frame, dvTime, type);
		++m_counter;
		m_time += frame->duration;

		const auto gap = tape.Frame(position);
		if (position && tape.IsSettled()) {
			m_tapeMap.Add(tape.Restarts(), *position, dvTime);
			m_lastPosition = position;
		}
		if (dvTime > 0) {
			m_lastRecordedAt = dvTime;
		}
		if (gap) {
			AddGap(*gap, m_tapeMap.Unique(gap->position), dvTime);
		}
		if (const auto input = Input()) {
			m_dropped = input->GetDroppedFrames() - m_droppedBase;
		}
		m_report->SetTotals(m_counter, m_dropped, m_frameRate);

		if (!tape.IsMoving()) {
			movingWhileHeld = 0;
			ResumeStep(true, now);
		} else {
			m_resume.Moving(now);
			if (m_tapeHeld && ++movingWhileHeld >= kPlayingAgainSeconds * m_frameRate) {
				movingWhileHeld = 0;
				if (GetDeckMode() == windv::DeckMode::Playing) {
					m_tapeHeld = false; // Play was pressed on the camcorder itself
				}
			}
			if (m_resuming.exchange(false) && (tape.HasMoved() || !fromStart)) {
				const auto took = std::chrono::duration_cast<std::chrono::seconds>(now - m_interruptedSince);
				m_report->AddInterruption(m_interruptedAt, L"the video had stopped; went on after " +
				                                               std::to_wstring(took.count()) + L" s of trying");
				WriteReport();
			}
		}

		const REFERENCE_TIME captureTime = m_captureTime;
		if (captureTime && m_time >= captureTime) {
			m_captureTime = 0;
			stopItself(StopReason::Duration, L"captured the requested length");
		} else if (tape.Ended(m_signalLossSeconds, m_frameRate)) {
			stopItself(StopReason::TapeStopped, L"the tape stopped or is blank");
		} else if (neverPlayed()) {
			stopItself(StopReason::TapeStopped, neverPlayedText);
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
		if (m_state != Idle) { // else Destroy() cut it short
			ReportError(e.Message());
		}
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
