#include "stdafx.h"
#include "nvidia_components_dialog.h"

#include "Emu/RSX/Streamline/sl_components.h"

#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QEventLoop>
#include <QFontDatabase>
#include <QLabel>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressDialog>
#include <QPushButton>
#include <QTabWidget>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>

#ifdef HAVE_NVIDIA_STREAMLINE
#include "curl_handle.h"
#endif

#include <atomic>
#include <functional>

LOG_CHANNEL(sl_log, "NVIDIA");

namespace
{
	QString display_text(const std::string& text)
	{
		// Exact bytes are kept for hashing; only line endings are normalized for display
		return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size())).replace("\r\n", "\n");
	}

	// Modal license prompt. Accept stays disabled until the box is ticked.
	bool ask_license_acceptance(QWidget* parent, const QString& intro, const std::vector<nvidia_sl::license_text>& licenses)
	{
		QDialog dlg(parent);
		dlg.setWindowTitle(QObject::tr("NVIDIA License"));
		dlg.setMinimumSize(720, 560);

		QVBoxLayout* layout = new QVBoxLayout(&dlg);

		QLabel* label = new QLabel(intro, &dlg);
		label->setWordWrap(true);
		label->setTextFormat(Qt::PlainText);
		layout->addWidget(label);

		QTabWidget* tabs = new QTabWidget(&dlg);
		for (const auto& lic : licenses)
		{
			QPlainTextEdit* view = new QPlainTextEdit(tabs);
			view->setReadOnly(true);
			view->setLineWrapMode(QPlainTextEdit::WidgetWidth);
			view->setPlainText(display_text(lic.text));
			tabs->addTab(view, QString::fromStdString(lic.title));
		}
		layout->addWidget(tabs, 1);

		QCheckBox* accept_box = new QCheckBox(QObject::tr("I have read and accept the license terms above."), &dlg);
		layout->addWidget(accept_box);

		QDialogButtonBox* buttons = new QDialogButtonBox(&dlg);
		QPushButton* accept = buttons->addButton(QObject::tr("Accept"), QDialogButtonBox::AcceptRole);
		buttons->addButton(QObject::tr("Decline"), QDialogButtonBox::RejectRole);
		accept->setEnabled(false);
		layout->addWidget(buttons);

		QObject::connect(accept_box, &QCheckBox::toggled, accept, &QPushButton::setEnabled);
		QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
		QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);

		return dlg.exec() == QDialog::Accepted && accept_box->isChecked();
	}

	struct job_progress
	{
		std::atomic<u64> done{0};
		std::atomic<u64> total{0};
		std::atomic<bool> cancel{false};
		std::atomic<bool> finished{false};
	};

	// Runs work on a thread while a modal progress dialog keeps the UI responsive. Returns false if cancelled.
	bool run_with_progress(QWidget* parent, const QString& title, const QString& label, bool cancellable, job_progress& progress, std::function<void()> work)
	{
		QProgressDialog dlg(label, cancellable ? QObject::tr("Cancel") : QString(), 0, 0, parent);
		dlg.setWindowTitle(title);
		dlg.setWindowModality(Qt::WindowModal);
		dlg.setAutoClose(false);
		dlg.setAutoReset(false);
		dlg.setMinimumDuration(0);

		if (!cancellable)
		{
			dlg.setCancelButton(nullptr);
		}

		QThread* thread = QThread::create([&progress, work = std::move(work)]()
		{
			work();
			progress.finished = true;
		});

		QEventLoop loop;
		QTimer timer;
		QObject::connect(&timer, &QTimer::timeout, &dlg, [&]()
		{
			const u64 total = progress.total;
			const u64 done = progress.done;

			if (total > 0)
			{
				// Progress in KiB keeps the values inside int range
				dlg.setMaximum(static_cast<int>(total >> 10));
				dlg.setValue(static_cast<int>(std::min(done, total) >> 10));
				dlg.setLabelText(QObject::tr("%0\n%1 of %2 MiB").arg(label).arg(done / 1048576.0, 0, 'f', 1).arg(total / 1048576.0, 0, 'f', 1));
			}

			if (progress.finished)
			{
				loop.quit();
			}
		});
		QObject::connect(&dlg, &QProgressDialog::canceled, &dlg, [&]()
		{
			progress.cancel = true;
		});

		dlg.show();
		thread->start();
		timer.start(100);
		loop.exec();
		timer.stop();
		thread->wait();
		delete thread;

		return !progress.cancel;
	}

#ifdef HAVE_NVIDIA_STREAMLINE
	struct download_state
	{
		CURL* curl = nullptr;
		std::vector<u8> data;
		job_progress* progress = nullptr;
		u64 limit = 0;
		bool too_large = false;
	};

	usz write_cb(char* ptr, usz size, usz nmemb, void* user)
	{
		auto* st = static_cast<download_state*>(user);
		const usz n = size * nmemb;

		if (st->data.size() + n > st->limit)
		{
			st->too_large = true;
			return 0; // aborts the transfer
		}

		if (st->data.empty())
		{
			// One allocation for the whole archive instead of repeated growth of a ~263 MiB buffer
			curl_off_t length = -1;
			if (curl_easy_getinfo(st->curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length) == CURLE_OK && length > 0 && static_cast<u64>(length) <= st->limit)
			{
				st->data.reserve(static_cast<usz>(length));
			}
		}

		st->data.insert(st->data.end(), reinterpret_cast<const u8*>(ptr), reinterpret_cast<const u8*>(ptr) + n);
		st->progress->done = st->data.size();
		return n;
	}

	int xferinfo_cb(void* user, curl_off_t dltotal, curl_off_t, curl_off_t, curl_off_t)
	{
		auto* st = static_cast<download_state*>(user);
		if (dltotal > 0)
		{
			st->progress->total = static_cast<u64>(dltotal);
		}
		return st->progress->cancel ? 1 : 0;
	}

	// Downloads the pinned archive. HTTPS only, including redirects; the size is capped. The bytes are checked
	// against the pinned SHA-256 by prepare_install, so the CDN host GitHub redirects to does not matter.
	bool download_archive(job_progress& progress, std::vector<u8>& out, std::string& error)
	{
		rpcs3::curl::curl_handle curl;
		CURL* c = curl.get_curl();

		if (!c)
		{
			error = "curl initialization failed";
			return false;
		}

		download_state st;
		st.curl = c;
		st.progress = &progress;
		st.limit = nvidia_sl::archive_max_size();

		const std::string url(nvidia_sl::archive_url());

		bool ok = true;
		const auto set = [&](CURLoption opt, auto value)
		{
			ok = ok && curl_easy_setopt(c, opt, value) == CURLE_OK;
		};

		set(CURLOPT_URL, url.c_str());
		set(CURLOPT_PROTOCOLS_STR, "https");
		set(CURLOPT_REDIR_PROTOCOLS_STR, "https");
		set(CURLOPT_FOLLOWLOCATION, 1L);
		set(CURLOPT_MAXREDIRS, 5L);
		set(CURLOPT_FAILONERROR, 1L);
		set(CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(st.limit));
		set(CURLOPT_CONNECTTIMEOUT, 15L);
		set(CURLOPT_LOW_SPEED_LIMIT, 1024L);
		set(CURLOPT_LOW_SPEED_TIME, 30L);
		set(CURLOPT_WRITEFUNCTION, write_cb);
		set(CURLOPT_WRITEDATA, &st);
		set(CURLOPT_XFERINFOFUNCTION, xferinfo_cb);
		set(CURLOPT_XFERINFODATA, &st);
		set(CURLOPT_NOPROGRESS, 0L);

		if (!ok)
		{
			error = "curl setup failed";
			return false;
		}

		sl_log.notice("Downloading %s", url);
		curl.reset_error_buffer();
		const CURLcode res = curl_easy_perform(c);

		if (res != CURLE_OK)
		{
			if (progress.cancel)
			{
				error = "Cancelled.";
			}
			else if (st.too_large || res == CURLE_FILESIZE_EXCEEDED)
			{
				error = "The download is larger than expected.";
			}
			else
			{
				error = curl.get_verbose_error(res);
			}

			sl_log.error("Download failed: %s", error);
			return false;
		}

		out = std::move(st.data);
		sl_log.notice("Downloaded %u bytes", out.size());
		return true;
	}
#endif
}

namespace nvidia_components
{
	bool download_and_install(QWidget* parent)
	{
#ifndef HAVE_NVIDIA_STREAMLINE
		QMessageBox::information(parent, QObject::tr("NVIDIA DLSS"), QObject::tr("NVIDIA DLSS is only available in the x64 Windows build."));
		return false;
#else
		const QString intro = QObject::tr(
			"RPCS3 can download NVIDIA's DLSS components (Streamline SDK %0) from NVIDIA's official GitHub release:\n%1\n\n"
			"These components are not part of RPCS3 and are not covered by RPCS3's license. They are provided by NVIDIA "
			"under the license terms below. Nothing is downloaded unless you accept them.")
			.arg(QString::fromUtf8(nvidia_sl::sdk_version().data(), static_cast<qsizetype>(nvidia_sl::sdk_version().size())))
			.arg(QString::fromUtf8(nvidia_sl::archive_url().data(), static_cast<qsizetype>(nvidia_sl::archive_url().size())));

		if (!ask_license_acceptance(parent, intro, nvidia_sl::required_licenses()))
		{
			return false;
		}

		std::string error;
		if (!nvidia_sl::record_license_acceptance(error))
		{
			QMessageBox::critical(parent, QObject::tr("NVIDIA DLSS"), QString::fromStdString(error));
			return false;
		}

		// Download
		std::vector<u8> archive;
		job_progress download_progress;
		bool downloaded = false;

		if (!run_with_progress(parent, QObject::tr("NVIDIA DLSS"), QObject::tr("Downloading NVIDIA components..."), true, download_progress, [&]()
			{
				downloaded = download_archive(download_progress, archive, error);
			}))
		{
			return false;
		}

		if (!downloaded)
		{
			QMessageBox::critical(parent, QObject::tr("NVIDIA DLSS"), QObject::tr("Download failed:\n%0").arg(QString::fromStdString(error)));
			return false;
		}

		// Verify and stage
		nvidia_sl::prepare_result prepared;
		job_progress verify_progress;

		run_with_progress(parent, QObject::tr("NVIDIA DLSS"), QObject::tr("Verifying NVIDIA components..."), false, verify_progress, [&]()
		{
			prepared = nvidia_sl::prepare_install(archive, &verify_progress.cancel);
		});

		archive.clear();
		archive.shrink_to_fit();

		if (!prepared.staged)
		{
			sl_log.error("Installation failed: %s", prepared.error);
			QMessageBox::critical(parent, QObject::tr("NVIDIA DLSS"), QObject::tr("The downloaded components failed verification and were not installed:\n%0").arg(QString::fromStdString(prepared.error)));
			return false;
		}

		// License files in the archive that differ from what was accepted before the download
		if (!prepared.staged->unknown_licenses.empty())
		{
			const QString more = QObject::tr(
				"The downloaded package contains license terms for the components that differ from the ones you already accepted. "
				"Accept them to install, or decline to discard the download.");

			if (!ask_license_acceptance(parent, more, prepared.staged->unknown_licenses))
			{
				return false; // the staging folder is removed with the staged install
			}
		}

		if (!nvidia_sl::commit_install(std::move(prepared.staged), error))
		{
			QMessageBox::critical(parent, QObject::tr("NVIDIA DLSS"), QString::fromStdString(error));
			return false;
		}

		const nvidia_sl::status st = nvidia_sl::query_status();
		const QString fg_note = st.frame_generation ? QString() : QObject::tr("\n\nThe frame generation files did not pass verification and were not installed. Super Resolution is available.");

		QMessageBox::information(parent, QObject::tr("NVIDIA DLSS"), QObject::tr("NVIDIA components were verified and installed to:\n%0%1").arg(QString::fromStdString(st.directory)).arg(fg_note));
		return true;
#endif
	}

	bool remove(QWidget* parent)
	{
		if (QMessageBox::question(parent, QObject::tr("NVIDIA DLSS"), QObject::tr("Remove the downloaded NVIDIA components and the record of your license acceptance?")) != QMessageBox::Yes)
		{
			return false;
		}

		std::string error;
		if (!nvidia_sl::uninstall(error))
		{
			QMessageBox::critical(parent, QObject::tr("NVIDIA DLSS"), QString::fromStdString(error));
			return false;
		}

		return true;
	}
}
