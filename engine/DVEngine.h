// DVEngine.h : owns the DV pipeline, its state machine and worker thread
//
// Capture: CDVInput -> FrameQueue -> worker -> CAVIWriter (+ CMonitor preview)
// Record:  CAVIJoiner -> FrameQueue -> worker -> CDVOutput (+ CMonitor preview)
//
// Public methods are called from one controlling thread, which must be in the
// COM multithreaded apartment. Events arrive on worker threads.
#pragma once

#include "DShowBase.h"
#include "CaptureReport.h"
#include "CaptureResume.h"
#include "FrameInterfaces.h"
#include "FrameQueue.h"
#include "TapeMap.h"
#include "TapeRepair.h"
#include "TapeRewind.h"
#include "TransportLogic.h"

class CAVIJoiner;
class CAVIWriter;
class CDVInput;
class CDVOutput;
class CMonitor;

// Notifications from the engine. Called on worker threads: implementations
// must only post to their own thread, never call back into the engine.
class DVEngineEvents {
public:
	// The DV recording timestamp changed; read it with DVEngine::GetDVTime().
	virtual void OnDVTimeChanged() = 0;
	// A worker failed; fetch the message with DVEngine::TakeError().
	virtual void OnError() = 0;
	// Something is wrong with a captured file, but the engine carries on; fetch
	// the message with DVEngine::GetFileProblem().
	virtual void OnFileProblem() = 0;

protected:
	~DVEngineEvents() = default;
};

class DVEngine : private CFrameHandler {
public:
	enum State { Idle, RecordPaused, Recording, CapturePaused, Capturing, Finished, Repairing, Rewinding };
	// Why the pipeline reached Finished on its own.
	enum class StopReason {
		None,
		Duration,
		EndOfFiles,
		SignalLost,
		DiskFull,
		TapeStopped,
		RepairDone,
		RepairFailed,
		RewindFailed,
	};

	explicit DVEngine(DVEngineEvents* events);
	~DVEngine() override;

	DVEngine(const DVEngine&) = delete;
	DVEngine& operator=(const DVEngine&) = delete;

	// Settings; written by the controlling thread, read by the worker threads.
	std::atomic<bool> m_type2AVI{true};
	std::atomic<int> m_discontinuityThreshold{1};
	std::atomic<int> m_maxAVIFrames{25 * 60 * 15};
	std::atomic<int> m_everyNth{1};
	std::atomic<bool> m_recordPreview{true};
	std::atomic<bool> m_DVctrl{false};
	std::atomic<int> m_previewVolume{100};
	std::atomic<bool> m_previewMuted{false};
	// Capture: stop (and finish the file) after this many seconds without a DV
	// signal or with the tape standing still, e.g. at the end of the tape. 0
	// keeps waiting.
	std::atomic<int> m_signalLossSeconds{0};

	// The window the preview is drawn into; takes effect at the next Build*().
	void SetPreviewWindow(HWND hWnd) { m_previewWnd = hWnd; }
	// Call when the preview window has been resized.
	void ResizePreview();

	State GetState() const { return m_state; }
	// Losses in this capture, or in the last one until REC is pressed again:
	// frames the driver dropped, and frames missing by the tape's own timecode.
	long GetDropped() const { return m_dropped; }
	long GetMissing() const { return m_missing; }
	long GetGaps() const { return m_gaps; }
	// Missing frames that StartRepair can go and look for; 0 while capturing.
	long GetRepairable() const { return m_repairable; }
	// While repairing: the stretch of tape being captured again, from 1; 0 while
	// rewinding to the start.
	int GetRepairStretch() const { return m_repairStretch; }
	int GetRepairStretches() const { return m_repairStretches; }
	// Capturing, but the video has stopped and the engine tries to go on.
	bool IsResuming() const { return m_resuming; }
	std::size_t GetQueueLoad() const;
	std::size_t GetQueueCapacity() const;
	long GetCounter() const { return m_counter; }
	// Frames written to the file currently being captured; -1 when idle.
	long GetFileFrameCount() const { return m_fileFrameCount; }
	REFERENCE_TIME GetTime() const { return m_time; }
	std::time_t GetDVTime() const { return m_dvTime; }
	// Frames delivered by the source since the pipeline was built; shows whether
	// a signal is arriving at all.
	long GetFramesReceived() const { return m_framesReceived; }
	// Why the last capture or recording ended by itself (state Finished).
	StopReason GetStopReason() const { return m_stopReason; }
	// Returns and clears the last error reported by a worker thread.
	std::wstring TakeError();
	std::wstring GetFileProblem();

	void Destroy();

	void BuildCapturing(const std::wstring& device);
	// fromStart: wind the tape back to the start first (see TapeRewind.h).
	void StartCapturing(const std::wstring& filename, const std::wstring& dtformat, int ndigits,
	                    REFERENCE_TIME captureTime = 0, bool fromStart = false);
	void StopCapturing(); // or repairing, or rewinding
	// Runs the tape back to the missing parts of the last capture and captures
	// them again, into files of their own (see TapeRepair.h). Ends by itself.
	void StartRepair();
	void BuildRecording(const std::wstring& filenames, const std::wstring& device);
	void StartRecording();
	void StopRecording();

	// Deck transport. Buttons act on the capture source only; while recording to
	// tape the deck follows Start/StopRecording. Independent of m_DVctrl.
	bool CanControlDeck() const;
	windv::DeckMode GetDeckMode();
	void Transport(windv::DeckCommand command);

private:
	struct CaptureTarget {
		std::wstring filename, dtformat;
		int ndigits = 0;
	};

	// CFrameHandler: frames from the source, on its streaming thread.
	void HandleFrame(REFERENCE_TIME duration, std::span<const BYTE> frame) override;
	void EndOfStream() override;
	void SourceError(const std::wstring& message) override;

	void CapturingThread(std::stop_token stop);
	void RecordingThread(std::stop_token stop);
	void CaptureLoop();
	void RecordLoop();
	void FinishWriter();
	// Writes a frame of the capture. If that fails, goes on in a new file.
	void WriteFrame(const windv::FrameQueue::Frame& frame, std::time_t dvTime, const CMediaType& type);
	// FinishWriter() for a capture that goes on, whatever happens to the file.
	void CloseCaptureFile();
	// Writing failed, with this many frames in the file: notes what may be lost.
	// Throws if it happens too often.
	void RecoverWriter(const std::wstring& message, long framesInFile);
	// position: the gap's unique one.
	void AddGap(const windv::TapeMonitor::Gap& gap, long position, std::time_t recordedAt, bool inClosedFile = false);
	// The video has stopped (signal: there is a still picture): tries to go on.
	void ResumeStep(bool signal, windv::CaptureResume::Clock::time_point now);
	void Reconnect();
	// Presses Play, unless the user has stopped the capture or the tape.
	void PlayOn();
	std::shared_ptr<CDVInput> Input() const;
	void SetInput(std::shared_ptr<CDVInput> input);
	// Keeps the repair going; frame is nullopt when none arrived for a moment.
	void RepairStep(const std::optional<windv::FrameQueue::Frame>& frame, std::time_t dvTime, const CMediaType& type);
	void FinishRepair(const std::wstring& reason);
	// Keeps the rewinding going, and starts the capture after it.
	void RewindStep();
	// Finishes the file and the report of the capture that just ended.
	void FinishCapture(const std::wstring& reason, bool failed = false);
	void WriteReport();
	// Moves Capturing (or Recording) to Finished, recording why.
	void FinishOnItsOwn(State from, StopReason reason);
	void ReportError(const std::wstring& message);
	void NotifyTimeChange(std::time_t dvTime);
	void StartWorker(void (DVEngine::*worker)(std::stop_token));
	void CreateMonitor(const CMediaType& type);

	DVEngineEvents* const m_events;
	HWND m_previewWnd = nullptr;
	std::atomic<State> m_state{Idle};

	std::unique_ptr<CAVIJoiner> m_aviJoiner;
	// Only touched by the capture thread.
	std::unique_ptr<CAVIWriter> m_aviWriter;
	std::optional<windv::CaptureReport> m_report;
	std::wstring m_reportFile;
	bool m_inCapture = false;
	long m_writeFailures = 0;
	long m_writerCounter = 0; // frames for the current file, written or not
	long m_droppedBase = 0;   // what the driver counted before this capture
	windv::CaptureResume m_resume;
	std::optional<windv::ResumeCheck> m_resumeCheck;
	std::optional<long> m_lastPosition; // of the last captured frame
	std::time_t m_lastRecordedAt = 0;
	std::time_t m_interruptedAt = 0;
	windv::CaptureResume::Clock::time_point m_interruptedSince; // the same, but no one sets this clock
	// Likewise: the last capture's missing parts (at unique positions), kept
	// until the next REC, and the repair of them.
	windv::TapeMap m_tapeMap;
	std::vector<windv::TapeMonitor::Gap> m_gapList;
	CaptureTarget m_repairTarget;
	int m_frameRate = 25;
	std::optional<windv::TapeRepair> m_repair;
	long m_repairFrames = 0; // missing when the repair started
	windv::TapeRepair::Clock::time_point m_nextRepairPoll;
	std::optional<windv::TapeRewind> m_rewind;
	windv::TapeRewind::Clock::time_point m_nextRewindStep;
	bool m_rewound = false; // this capture began with rewinding, so Play is up to us

	// The capture thread replaces it to connect again, so use Input().
	std::shared_ptr<CDVInput> m_dvInput;
	mutable std::mutex m_inputMutex;
	std::wstring m_inputDevice;
	std::unique_ptr<CDVOutput> m_dvOutput;
	std::unique_ptr<CMonitor> m_monitor;
	std::unique_ptr<windv::FrameQueue> m_queue;
	std::jthread m_thread;

	std::mutex m_mutex; // guards m_target, m_error and m_fileProblem
	CaptureTarget m_target;
	std::wstring m_error;
	std::wstring m_fileProblem;

	std::atomic<long> m_dropped{0};
	std::atomic<long> m_missing{0};
	std::atomic<long> m_gaps{0};
	std::atomic<long> m_repairable{0};
	std::atomic<int> m_repairStretch{0};
	std::atomic<int> m_repairStretches{0};
	std::atomic<bool> m_resuming{false};
	// The user has paused or wound the tape from here: leave it alone.
	std::atomic<bool> m_tapeHeld{false};
	// Goes up with every REC, so the capture thread can tell two captures apart.
	std::atomic<long> m_session{0};
	// Frames received when capture was stopped: the ones still in the queue
	// belong to the capture and are written before it ends.
	std::atomic<long> m_captureUntil{0};
	std::atomic<long> m_counter{-1};
	std::atomic<long> m_fileFrameCount{-1};
	std::atomic<REFERENCE_TIME> m_time{-1};
	std::atomic<REFERENCE_TIME> m_captureTime{0};
	std::atomic<std::time_t> m_dvTime{0};
	std::atomic<long> m_framesReceived{0};
	std::atomic<StopReason> m_stopReason{StopReason::None};
};
