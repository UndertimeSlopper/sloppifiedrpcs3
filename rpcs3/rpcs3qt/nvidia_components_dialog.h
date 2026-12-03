#pragma once

#include <QString>

class QWidget;

// User-facing flow for NVIDIA's DLSS components (DESIGN.md D9 to D11). Plain functions, no Q_OBJECT (D15).
namespace nvidia_components
{
	// Shows NVIDIA's license and requires acceptance, then downloads the pinned archive from NVIDIA's GitHub
	// release, verifies it and installs the verified files. Returns true if components were installed.
	bool download_and_install(QWidget* parent);

	// Asks for confirmation, then removes the components and the license acceptance record.
	bool remove(QWidget* parent);
}
