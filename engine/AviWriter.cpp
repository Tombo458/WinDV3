// AviWriter.cpp : writing captured DV frames to AVI files

#include "DShowBase.h"
#include "AviWriter.h"

#include "CaptureNaming.h"
#include "DShowError.h"
#include "FileFind.h"
#include "TimeFormat.h"

namespace {

// Closing a file happens on the capture thread, so this has to stay well below
// what the capture queue can hold (kCaptureQueueFrames in DVEngine.cpp).
constexpr long kFinishTimeoutMs = 15000;

// A virus scanner or indexer may hold a file that was just closed for a moment.
constexpr int kRenameAttempts = 30;
constexpr DWORD kRenameRetryMs = 100;

// Next free capture filename for base + formatted date (see CaptureNaming.h).
std::wstring NextCaptureFilename(const std::wstring& base, const std::wstring& dtformat, int ndigits, std::time_t tim)
{
	if (tim <= 0) {
		tim = std::time(nullptr);
	}
	const std::wstring stem = windv::CaptureStem(base, windv::FormatTime(dtformat, tim));

	std::vector<std::wstring> existing;
	for (const FoundFile& file : FindFiles(windv::CaptureSearchPattern(stem))) {
		existing.push_back(file.name);
	}
	return windv::NextCaptureFilename(stem, ndigits, existing);
}

} // namespace

CAVIWriter::CAVIWriter(const std::wstring& base, const std::wstring& dtformat, int ndigits, std::time_t dvTime,
                       bool type2AVI, const CMediaType& type)
    : COutputGraph(type), m_dvTime(dvTime), m_base(base), m_dtformat(dtformat), m_ndigits(ndigits)
{
	m_tmpfile = NextCaptureFilename(m_base, L"~" + m_dtformat, m_ndigits, m_dvTime);
	m_failureMessage = L"Can't write " + m_tmpfile;

	CComPtr<IBaseFilter> mux;
	CComPtr<IFileSinkFilter> sink;
	CheckHR(m_GB->SetOutputFileName(&MEDIASUBTYPE_Avi, m_tmpfile.c_str(), &mux, &sink), L"Can't create " + m_tmpfile);
	if (CComQIPtr<IFileSinkFilter2> sink2 = sink) {
		sink2->SetMode(AM_FILE_OVERWRITE);
	}

	if (type2AVI) {
		CComPtr<IBaseFilter> splitter;
		CheckHR(splitter.CoCreateInstance(CLSID_DVSplitter), L"Can't create the DV splitter");
		CheckHR(m_FG->AddFilter(splitter, L"DV splitter"), L"Can't add the DV splitter");
		CheckHR(m_GB->RenderStream(nullptr, &MEDIATYPE_Interleaved, m_outputFilterRef, nullptr, splitter),
		        L"Can't connect the DV splitter");
		CheckHR(m_GB->RenderStream(nullptr, &MEDIATYPE_Video, splitter, nullptr, mux),
		        L"Can't connect the video stream to the AVI writer");
		CheckHR(m_GB->RenderStream(nullptr, &MEDIATYPE_Audio, splitter, nullptr, mux),
		        L"Can't connect the audio stream to the AVI writer");
	} else {
		CheckHR(m_GB->RenderStream(nullptr, &MEDIATYPE_Interleaved, m_outputFilterRef, nullptr, mux),
		        L"Can't connect the AVI writer");
	}
#ifdef DEBUG
	DumpGraph(m_FG, 0);
#endif
	CheckSucceeded(m_MC->Run(), L"Can't start writing " + m_tmpfile);
}

CAVIWriter::~CAVIWriter()
{
	if (m_finished) {
		return;
	}
	try {
		Finish();
	} catch (const DShowError& e) {
		OutputDebugStringW((e.Message() + L"\n").c_str());
	}
}

CAVIWriter::Result CAVIWriter::Finish()
{
	Result result{m_tmpfile, {}};
	if (m_finished) {
		return result;
	}
	m_finished = true;

	std::optional<DShowError> failure;
	try {
		CheckForErrors(); // what HandleFrame hasn't seen yet
	} catch (const DShowError& e) {
		failure.emplace(e);
	}

	DeliverEndOfStream();
	if (!m_failed) {
		const HRESULT hr = WaitForCompletion(kFinishTimeoutMs);
		if (hr == E_ABORT) {
			result.problem = L"The disk was too slow to close this file in time, so its end may be damaged";
		} else if (FAILED(hr)) {
			failure.emplace(m_failureMessage, hr);
		}
	}
	m_MC->Stop();

	// Even a file that failed keeps what was written, under its proper name.
	DWORD error = ERROR_SUCCESS;
	for (int attempt = 0; attempt < kRenameAttempts; ++attempt) {
		if (attempt > 0) {
			Sleep(kRenameRetryMs);
		}
		const std::wstring filename = NextCaptureFilename(m_base, m_dtformat, m_ndigits, m_dvTime);
		if (MoveFileExW(m_tmpfile.c_str(), filename.c_str(), 0)) {
			error = ERROR_SUCCESS;
			result.filename = filename;
			break;
		}
		error = GetLastError();
	}
	if (error != ERROR_SUCCESS) {
		const DShowError rename(L"Can't rename " + m_tmpfile, HRESULT_FROM_WIN32(error));
		result.problem += (result.problem.empty() ? L"" : L". ") + rename.Message();
	}

	if (failure) {
		throw DShowError(*failure);
	}
	return result;
}
