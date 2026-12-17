#pragma once

#include "Utilities/File.h"

#include <windows.h>

namespace uwp_storage
{
	// These are synchronous native disk handles. A removable drive can fill up or disappear
	// mid-transfer, so report a short/failed write to the UI instead of the core's fatal I/O path.
	inline bool write_all(const fs::file& file, const void* data, usz size)
	{
		DWORD written = 0;
		return file && size <= MAXDWORD && WriteFile(file.get_handle(), data, static_cast<DWORD>(size), &written, nullptr)
			&& written == size;
	}
}
