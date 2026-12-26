// AviWriter.h : writing captured DV frames to AVI files
#pragma once

#include "DShowBase.h"
#include "DShowError.h"
#include "OutputGraph.h"

#include <optional>

// Writes one AVI file. The file is written under a temporary "~" name and moved
// to its final name in Finish(), once the DV timestamp for the name is known.
class CAVIWriter : public COutputGraph {
public:
	CAVIWriter(const std::wstring& base, const std::wstring& dtformat, int ndigits, std::time_t dvTime, bool type2AVI,
	           const CMediaType& type);
	~CAVIWriter() override;

	struct Result {
		std::wstring filename;             // the finished file, with its folder
		std::wstring problem;              // what went wrong if the file may need attention, or ""
		std::optional<DShowError> failure; // writing it failed: its end is missing
	};

	// Flushes the file and renames it. A file that was slow to close or couldn't
	// be renamed is only a problem.
	Result Finish();

	std::time_t m_dvTime; // used for the final name; 0 means "now"

private:
	std::wstring m_tmpfile, m_base, m_dtformat;
	int m_ndigits;
	bool m_finished = false;
};
