#include "Qt_MainForm.h"
#include "ui_MainForm.h"
#include "CPdfRenderer.h"
#include "json.hpp"

#include <QCloseEvent>
#include <QCursor>
#include <QHideEvent>
#include <QMetaObject>
#include <QShowEvent>
#include <QStringList>
#include <QTimer>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QMarginsF>
#include <QtGui/QGuiApplication>
#include <QtGui/QImage>
#include <QtGui/QPageLayout>
#include <QtGui/QPageSize>
#include <QtGui/QPainter>
#include <QtGui/QPdfWriter>
#include <QtGui/QScreen>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QListWidgetItem>
#include <QtWidgets/QMessageBox>
#include <algorithm>
#include <cmath>
#include <functional>
#include <set>

#ifdef _WIN32
#include <windows.h>
#include <commdlg.h>
#endif

namespace
{
  const int kModeAllPages    = 0;
  const int kModeFirstPage   = 1;
  const int kModeCustomRange = 2;

  std::wstring s_lastPickerDir;

  QString baseFileName(const std::wstring& path)
  {
    size_t pos = path.find_last_of(L"\\/");
    std::wstring name = (pos == std::wstring::npos) ? path : path.substr(pos + 1);
    return QString::fromStdWString(name);
  }

  QImage fibitmapToQImage(FIBITMAP* srcDib)
  {
    if (!srcDib)
    {
      return QImage();
    }

    FIBITMAP* dib24 = srcDib;
    bool ownsDib24 = false;
    unsigned int bpp = FreeImage_GetBPP(srcDib);
    if (bpp == 32)
    {
      RGBQUAD white = { 255, 255, 255, 0 };
      FIBITMAP* comp = FreeImage_Composite(srcDib, FALSE, &white);
      if (comp)
      {
        dib24 = FreeImage_ConvertTo24Bits(comp);
        FreeImage_Unload(comp);
        ownsDib24 = true;
      }
      else
      {
        dib24 = FreeImage_ConvertTo24Bits(srcDib);
        ownsDib24 = true;
      }
    }
    else if (bpp != 24)
    {
      dib24 = FreeImage_ConvertTo24Bits(srcDib);
      ownsDib24 = true;
    }

    if (!dib24)
    {
      return QImage();
    }

    int w = (int)FreeImage_GetWidth(dib24);
    int h = (int)FreeImage_GetHeight(dib24);
    if (w <= 0 || h <= 0)
    {
      if (ownsDib24) FreeImage_Unload(dib24);
      return QImage();
    }

    QImage img(w, h, QImage::Format_RGB888);
    if (!img.isNull())
    {
      for (int y = 0; y < h; ++y)
      {
        // FreeImage 24-bit DIB on Windows is bottom-up BGR
        const BYTE* srcLine = FreeImage_GetScanLine(dib24, h - 1 - y);
        uchar* dstLine = img.scanLine(y);
        for (int x = 0; x < w; ++x)
        {
          dstLine[x * 3 + 0] = srcLine[x * 3 + 2];
          dstLine[x * 3 + 1] = srcLine[x * 3 + 1];
          dstLine[x * 3 + 2] = srcLine[x * 3 + 0];
        }
      }

      unsigned int dpmX = FreeImage_GetDotsPerMeterX(dib24);
      unsigned int dpmY = FreeImage_GetDotsPerMeterY(dib24);
      if (dpmX > 0) img.setDotsPerMeterX((int)dpmX);
      if (dpmY > 0) img.setDotsPerMeterY((int)dpmY);
    }

    if (ownsDib24)
    {
      FreeImage_Unload(dib24);
    }
    return img;
  }

  QImage loadScanPageToQImage(const ScanPageItem& item, float dpi)
  {
    FIBITMAP* dib = CScanner_FreeImage::loadPageToDIB(item, dpi, dpi);
    if (dib)
    {
      QImage img = fibitmapToQImage(dib);
      FreeImage_Unload(dib);
      if (!img.isNull())
      {
        return img;
      }
    }

    if (!item.isPdf && !item.isMultiTiff)
    {
      QImage direct(QString::fromStdWString(item.filePath));
      if (!direct.isNull())
      {
        return direct.convertToFormat(QImage::Format_RGB888);
      }
    }

    return QImage();
  }

  QImage combineImagesVertically(const std::vector<QImage>& images)
  {
    if (images.empty())
    {
      return QImage();
    }
    if (images.size() == 1)
    {
      return images[0];
    }

    int maxW = 0;
    long long sumH = 0;
    for (size_t i = 0; i < images.size(); ++i)
    {
      maxW = (std::max)(maxW, images[i].width());
      sumH += images[i].height();
    }
    if (maxW <= 0 || sumH <= 0)
    {
      return QImage();
    }

    int pad = (std::max)(8, (int)std::floor((double)maxW * 0.04 + 0.5));
    int gap = pad;
    long long rawW = (long long)maxW + (long long)pad * 2;
    long long rawH = sumH + (long long)pad * 2 + (long long)gap * (long long)(images.size() - 1);

    // Keep combined bitmap safe inside 32-bit x86 address space
    const double kMaxCombinedDim = 10000.0;
    double scale = 1.0;
    if ((double)rawW > kMaxCombinedDim || (double)rawH > kMaxCombinedDim)
    {
      double maxDim = (double)((rawW > rawH) ? rawW : rawH);
      scale = kMaxCombinedDim / maxDim;
    }

    int outW = (std::max)(1, (int)std::floor((double)rawW * scale + 0.5));
    int outH = (std::max)(1, (int)std::floor((double)rawH * scale + 0.5));

    QImage combined(outW, outH, QImage::Format_RGB888);
    if (combined.isNull())
    {
      return QImage();
    }
    combined.fill(Qt::white);

    QPainter painter(&combined);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);

    double curY = (double)pad * scale;
    for (size_t i = 0; i < images.size(); ++i)
    {
      double drawW = (double)images[i].width() * scale;
      double drawH = (double)images[i].height() * scale;
      double drawX = ((double)outW - drawW) * 0.5;
      painter.drawImage(QRectF(drawX, curY, drawW, drawH), images[i]);
      curY += drawH + (double)gap * scale;
    }
    painter.end();

    if (images[0].dotsPerMeterX() > 0)
    {
      combined.setDotsPerMeterX((int)std::floor(images[0].dotsPerMeterX() * scale + 0.5));
    }
    if (images[0].dotsPerMeterY() > 0)
    {
      combined.setDotsPerMeterY((int)std::floor(images[0].dotsPerMeterY() * scale + 0.5));
    }
    return combined;
  }

  bool saveQImageToFile(const QImage& img, const QString& filePath, SaveImageFormat fmt)
  {
    if (img.isNull())
    {
      return false;
    }

    const char* qtFmt = (fmt == SAVE_FMT_PNG) ? "PNG" : "JPG";
    int quality = (fmt == SAVE_FMT_PNG) ? -1 : 92;
    if (img.save(filePath, qtFmt, quality))
    {
      return true;
    }

#ifdef _WIN32
    // Fallback to FreeImage if Qt imageformat plugin is unavailable
    QImage rgb = (img.format() == QImage::Format_RGB888)
      ? img
      : img.convertToFormat(QImage::Format_RGB888);
    int w = rgb.width();
    int h = rgb.height();
    FIBITMAP* dib = FreeImage_Allocate(w, h, 24);
    if (!dib)
    {
      return false;
    }
    for (int y = 0; y < h; ++y)
    {
      const uchar* srcLine = rgb.constScanLine(y);
      BYTE* dstLine = FreeImage_GetScanLine(dib, h - 1 - y);
      for (int x = 0; x < w; ++x)
      {
        dstLine[x * 3 + 0] = srcLine[x * 3 + 2];
        dstLine[x * 3 + 1] = srcLine[x * 3 + 1];
        dstLine[x * 3 + 2] = srcLine[x * 3 + 0];
      }
    }
    if (rgb.dotsPerMeterX() > 0) FreeImage_SetDotsPerMeterX(dib, (unsigned)rgb.dotsPerMeterX());
    if (rgb.dotsPerMeterY() > 0) FreeImage_SetDotsPerMeterY(dib, (unsigned)rgb.dotsPerMeterY());

    FREE_IMAGE_FORMAT fif = (fmt == SAVE_FMT_PNG) ? FIF_PNG : FIF_JPEG;
    BOOL ok = FreeImage_SaveU(fif, dib, filePath.toStdWString().c_str(), 0);
    FreeImage_Unload(dib);
    return (ok != FALSE);
#else
    return false;
#endif
  }

  bool saveImagesToPdf(const std::vector<QImage>& pages, const QString& filePath, int dpi)
  {
    if (pages.empty())
    {
      return false;
    }

    QPdfWriter writer(filePath);
    writer.setPageSize(QPageSize(QPageSize::A4));
    writer.setPageMargins(QMarginsF(10.0, 10.0, 10.0, 10.0), QPageLayout::Millimeter);
    int pdfDpi = (dpi >= 100 && dpi <= 300) ? dpi : 200;
    writer.setResolution(pdfDpi);

    QPainter painter;
    if (!painter.begin(&writer))
    {
      return false;
    }
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);

    for (size_t i = 0; i < pages.size(); ++i)
    {
      if (i > 0 && !writer.newPage())
      {
        painter.end();
        return false;
      }

      const QImage& img = pages[i];
      if (img.isNull() || img.width() <= 0 || img.height() <= 0)
      {
        continue;
      }

      QSizeF pageSize((double)writer.width(), (double)writer.height());
      QSizeF scaled = QSizeF((double)img.width(), (double)img.height()).scaled(pageSize, Qt::KeepAspectRatio);
      QRectF target(
        (pageSize.width() - scaled.width()) * 0.5,
        (pageSize.height() - scaled.height()) * 0.5,
        scaled.width(),
        scaled.height());
      painter.drawImage(target, img);
    }

    painter.end();
    QFileInfo info(filePath);
    return info.exists() && info.size() > 0;
  }

  QString makeUniqueFilePath(const QDir& dir, const QString& baseName, const QString& ext)
  {
    QString candidate = dir.filePath(baseName + "." + ext);
    if (!QFileInfo::exists(candidate))
    {
      return candidate;
    }
    for (int n = 2; n < 1000; ++n)
    {
      candidate = dir.filePath(QString("%1_%2.%3").arg(baseName).arg(n).arg(ext));
      if (!QFileInfo::exists(candidate))
      {
        return candidate;
      }
    }
    return candidate;
  }

  bool isSupportedScanExtension(const QString& suffix)
  {
    QString s = suffix.toLower();
    return (s == "pdf" || s == "jpg" || s == "jpeg" || s == "png" ||
            s == "bmp" || s == "tif" || s == "tiff");
  }

  void writeLatestScanManifest(const QDir& dir, const QStringList& fileNames)
  {
    if (fileNames.isEmpty())
    {
      return;
    }
    try
    {
      nlohmann::json meta;
      nlohmann::json arr = nlohmann::json::array();
      for (int i = 0; i < fileNames.size(); ++i)
      {
        arr.push_back(fileNames[i].toUtf8().constData());
      }
      meta["files"] = arr;
      meta["updated_ms"] = QDateTime::currentMSecsSinceEpoch();

      std::string payload = meta.dump(2);
      QFile f(dir.filePath("latest_scan.json"));
      if (f.open(QIODevice::WriteOnly | QIODevice::Truncate))
      {
        f.write(payload.data(), (qint64)payload.size());
        f.close();
      }
    }
    catch (...)
    {
    }
  }

  bool readLatestScanManifest(const QDir& dir, std::vector<std::wstring>& outPaths, qint64& outManifestMtimeMs)
  {
    outPaths.clear();
    outManifestMtimeMs = 0;

    QString manifestPath = dir.filePath("latest_scan.json");
    QFileInfo manifestInfo(manifestPath);
    if (!manifestInfo.exists() || !manifestInfo.isFile())
    {
      return false;
    }

    QFile f(manifestPath);
    if (!f.open(QIODevice::ReadOnly))
    {
      return false;
    }
    QByteArray raw = f.read(1024 * 1024);
    f.close();

    qint64 maxMtime = manifestInfo.lastModified().toMSecsSinceEpoch();
    try
    {
      nlohmann::json meta = nlohmann::json::parse(raw.constData(), raw.constData() + raw.size());
      if (!meta.is_object() || !meta.contains("files") || !meta["files"].is_array())
      {
        return false;
      }
      const nlohmann::json& arr = meta["files"];
      for (size_t i = 0; i < arr.size(); ++i)
      {
        if (!arr[i].is_string())
        {
          continue;
        }
        QString relName = QFileInfo(QString::fromUtf8(arr[i].get<std::string>().c_str())).fileName();
        if (relName.isEmpty())
        {
          continue;
        }
        QFileInfo fi(dir.filePath(relName));
        if (fi.exists() && fi.isFile() && isSupportedScanExtension(fi.suffix()))
        {
          outPaths.push_back(QDir::toNativeSeparators(fi.absoluteFilePath()).toStdWString());
          qint64 fm = fi.lastModified().toMSecsSinceEpoch();
          if (fm > maxMtime) maxMtime = fm;
        }
      }
    }
    catch (...)
    {
      outPaths.clear();
      return false;
    }

    outManifestMtimeMs = maxMtime;
    return !outPaths.empty();
  }

#ifdef _WIN32
  void forceWindowToForeground(HWND hWnd)
  {
    if (!hWnd || !::IsWindow(hWnd))
    {
      return;
    }

    ::AllowSetForegroundWindow(ASFW_ANY);
    ::ShowWindow(hWnd, SW_RESTORE);
    ::SetWindowPos(hWnd, HWND_TOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);

    HWND hFg = ::GetForegroundWindow();
    DWORD fgTid = hFg ? ::GetWindowThreadProcessId(hFg, NULL) : 0;
    DWORD curTid = ::GetCurrentThreadId();
    bool attached = false;
    if (fgTid && fgTid != curTid)
    {
      attached = (::AttachThreadInput(curTid, fgTid, TRUE) != FALSE);
    }

    ::BringWindowToTop(hWnd);
    ::SetForegroundWindow(hWnd);
    ::SetActiveWindow(hWnd);

    if (attached)
    {
      ::AttachThreadInput(curTid, fgTid, FALSE);
    }
  }
#endif
}

MainForm::MainForm(QT_UI *pUI, QWidget *parent)
  : QDialog(parent)
  , ui(new Ui::MainForm)
  , m_pUI(pUI)
  , m_pModalRequest(NULL)
  , m_bScanStarted(false)
  , m_bFirstShow(true)
  , m_bEsclInitializing(false)
  , m_bEsclScanning(false)
{
  ui->setupUi(this);
  setWindowFlags((windowFlags() | Qt::Dialog | Qt::WindowStaysOnTopHint) & ~Qt::WindowContextHelpButtonHint);

  if (m_pUI && m_pUI->m_bSetup)
  {
    ui->pPushButton_Scan->setText(QApplication::translate("MainForm", "Save", 0));
  }

  UpdateControls();
  InitEsclControls();
  UpdateQueueSummary();
}

MainForm::MainForm(ModalForceUIRequest *pModalRequest, QWidget *parent)
  : QDialog(parent)
  , ui(new Ui::MainForm)
  , m_pUI(NULL)
  , m_pModalRequest(pModalRequest)
  , m_bScanStarted(false)
  , m_bFirstShow(true)
  , m_bEsclInitializing(false)
  , m_bEsclScanning(false)
{
  ui->setupUi(this);
  setWindowFlags((windowFlags() | Qt::Dialog | Qt::WindowStaysOnTopHint) & ~Qt::WindowContextHelpButtonHint);

  PopulateModalControls();
  InitEsclControls();
  UpdateQueueSummary();
}

MainForm::~MainForm()
{
  StopEsclWorker();
  delete ui;
}

void MainForm::BringDialogToFront()
{
  raise();
  activateWindow();
#ifdef _WIN32
  forceWindowToForeground((HWND)this->winId());
#endif
}

void MainForm::showEvent(QShowEvent *evShow)
{
  QDialog::showEvent(evShow);

  if (m_bFirstShow)
  {
    m_bFirstShow = false;
    QScreen *screen = QGuiApplication::screenAt(QCursor::pos());
    if (!screen)
    {
      screen = QGuiApplication::primaryScreen();
    }
    if (screen)
    {
      QRect avail = screen->availableGeometry();
      move(avail.center() - rect().center());
    }

    BringDialogToFront();
    QTimer::singleShot(50, this, [this]() {
      if (isVisible())
      {
        BringDialogToFront();
      }
    });
  }
}

bool MainForm::OpenNativeMultiFilePicker()
{
#ifdef _WIN32
  std::vector<wchar_t> fileBuffer(65536, L'\0');

  OPENFILENAMEW ofn;
  ZeroMemory(&ofn, sizeof(ofn));
  ofn.lStructSize     = sizeof(ofn);
  ofn.hwndOwner       = (HWND)this->winId();
  ofn.lpstrFilter     =
    L"Supported Documents & Images (*.pdf;*.png;*.jpg;*.jpeg;*.bmp;*.tif;*.tiff)\0*.pdf;*.png;*.jpg;*.jpeg;*.bmp;*.tif;*.tiff\0"
    L"PDF Documents (*.pdf)\0*.pdf\0"
    L"Image Files (*.png;*.jpg;*.jpeg;*.bmp;*.tif;*.tiff)\0*.png;*.jpg;*.jpeg;*.bmp;*.tif;*.tiff\0"
    L"All Files (*.*)\0*.*\0\0";
  ofn.lpstrFile       = &fileBuffer[0];
  ofn.nMaxFile        = (DWORD)fileBuffer.size();
  ofn.lpstrTitle      = L"Select PDF or Image Files to Scan";
  ofn.lpstrInitialDir = s_lastPickerDir.empty() ? NULL : s_lastPickerDir.c_str();
  ofn.Flags           = OFN_EXPLORER | OFN_ALLOWMULTISELECT | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

  BOOL picked = GetOpenFileNameW(&ofn);
  BringDialogToFront();
  if (!picked)
  {
    return false;
  }

  std::vector<std::wstring> pickedPaths;
  const wchar_t* p = &fileBuffer[0];
  std::wstring firstToken(p);
  p += firstToken.size() + 1;

  if (*p == L'\0')
  {
    // Single file selected
    pickedPaths.push_back(firstToken);
    size_t slash = firstToken.find_last_of(L"\\/");
    if (slash != std::wstring::npos)
    {
      s_lastPickerDir = firstToken.substr(0, slash);
    }
  }
  else
  {
    // Multiple files selected: firstToken is directory, followed by null-separated filenames
    std::wstring dir = firstToken;
    s_lastPickerDir = dir;
    if (!dir.empty() && dir[dir.size() - 1] != L'\\' && dir[dir.size() - 1] != L'/')
    {
      dir += L'\\';
    }
    while (*p != L'\0')
    {
      std::wstring fileName(p);
      pickedPaths.push_back(dir + fileName);
      p += fileName.size() + 1;
    }
  }

  QStringList failedFiles;
  bool pdfEngineMissing = false;
  bool addedAny = false;

  for (size_t i = 0; i < pickedPaths.size(); ++i)
  {
    bool isPdf = false;
    bool isMultiTiff = false;
    int pageCount = CScanner_FreeImage::getFilePageCount(pickedPaths[i], isPdf, isMultiTiff);
    if (pageCount <= 0)
    {
      if (isPdf && !CPdfRenderer::instance().ensureLoaded())
      {
        pdfEngineMissing = true;
      }
      failedFiles << baseFileName(pickedPaths[i]);
      continue;
    }

    SelectedFileEntry entry;
    entry.filePath    = pickedPaths[i];
    entry.pageCount   = pageCount;
    entry.isPdf       = isPdf;
    entry.isMultiTiff = isMultiTiff;
    m_files.push_back(entry);
    addedAny = true;
  }

  RefreshFileList();

  if (!failedFiles.isEmpty())
  {
    QString msg = QString("Could not open the following file(s):\n%1").arg(failedFiles.join("\n"));
    if (pdfEngineMissing)
    {
      msg += "\n\nNote: 32-bit pdfium.dll was not found in the TWAIN data source folder.";
    }
    QMessageBox::warning(this, "Virtual Scanner", msg);
  }

  return addedAny;
#else
  return false;
#endif
}

void MainForm::RefreshFileList()
{
  int prevRow = ui->pListWidget_Files->currentRow();
  ui->pListWidget_Files->clear();

  for (size_t i = 0; i < m_files.size(); ++i)
  {
    const SelectedFileEntry& entry = m_files[i];
    QString label = QString("%1  (%2 %3)")
      .arg(baseFileName(entry.filePath))
      .arg(entry.pageCount)
      .arg(entry.pageCount == 1 ? "page" : "pages");

    QListWidgetItem* item = new QListWidgetItem(label);
    item->setToolTip(QString::fromStdWString(entry.filePath));
    ui->pListWidget_Files->addItem(item);
  }

  if (!m_files.empty())
  {
    int targetRow = (prevRow >= 0 && prevRow < (int)m_files.size()) ? prevRow : (int)m_files.size() - 1;
    ui->pListWidget_Files->setCurrentRow(targetRow);
  }

  UpdateQueueSummary();
}

bool MainForm::ParsePageRange(const QString& rangeText, int totalPages, std::vector<int>& outZeroBasedIndices)
{
  outZeroBasedIndices.clear();
  if (totalPages <= 0)
  {
    return false;
  }

  QString trimmed = rangeText.trimmed();
  if (trimmed.isEmpty())
  {
    return false;
  }

  QStringList parts = trimmed.split(',', Qt::SkipEmptyParts);
  if (parts.isEmpty())
  {
    return false;
  }

  for (int i = 0; i < parts.size(); ++i)
  {
    QString token = parts[i].trimmed();
    int dashPos = token.indexOf('-');
    if (dashPos >= 0)
    {
      bool okStart = false;
      bool okEnd = false;
      int startPage = token.left(dashPos).trimmed().toInt(&okStart);
      int endPage   = token.mid(dashPos + 1).trimmed().toInt(&okEnd);
      if (!okStart || !okEnd || startPage < 1 || endPage < 1 || startPage > endPage)
      {
        return false;
      }
      for (int p = startPage; p <= endPage && p <= totalPages; ++p)
      {
        outZeroBasedIndices.push_back(p - 1);
      }
    }
    else
    {
      bool ok = false;
      int pageNum = token.toInt(&ok);
      if (!ok || pageNum < 1)
      {
        return false;
      }
      if (pageNum <= totalPages)
      {
        outZeroBasedIndices.push_back(pageNum - 1);
      }
    }
  }

  return !outZeroBasedIndices.empty();
}

bool MainForm::BuildQueuedPages(std::vector<ScanPageItem>& outPages, QString& outError) const
{
  outPages.clear();
  outError.clear();

  if (m_files.empty())
  {
    outError = "Please select at least one PDF or image file to scan.";
    return false;
  }

  int mode = ui->pComboBox_MultiPageMode->currentIndex();

  if (mode == kModeFirstPage)
  {
    for (size_t i = 0; i < m_files.size(); ++i)
    {
      const SelectedFileEntry& entry = m_files[i];
      outPages.push_back(ScanPageItem(entry.filePath, 0, entry.isPdf, entry.isMultiTiff));
    }
    return !outPages.empty();
  }

  // Expand all pages in file order
  std::vector<ScanPageItem> allPages;
  for (size_t i = 0; i < m_files.size(); ++i)
  {
    const SelectedFileEntry& entry = m_files[i];
    for (int p = 0; p < entry.pageCount; ++p)
    {
      allPages.push_back(ScanPageItem(entry.filePath, p, entry.isPdf, entry.isMultiTiff));
    }
  }

  if (mode == kModeAllPages)
  {
    outPages = allPages;
    return !outPages.empty();
  }

  // Custom page range (1-based across queued pages)
  std::vector<int> indices;
  if (!ParsePageRange(ui->pLineEdit_PageRange->text(), (int)allPages.size(), indices))
  {
    outError = QString("Invalid page range. Enter pages between 1 and %1 (e.g. 1-3 or 1,3).")
      .arg((int)allPages.size());
    return false;
  }

  for (size_t i = 0; i < indices.size(); ++i)
  {
    outPages.push_back(allPages[(size_t)indices[i]]);
  }
  return !outPages.empty();
}

void MainForm::UpdateQueueSummary()
{
  bool hasFiles = !m_files.empty();
  bool allowEdit = !m_bEsclScanning;
  ui->pPushButton_MoveUp->setEnabled(hasFiles && allowEdit);
  ui->pPushButton_MoveDown->setEnabled(hasFiles && allowEdit);
  ui->pPushButton_RemoveFile->setEnabled(hasFiles && allowEdit);
  ui->pPushButton_ClearFiles->setEnabled(hasFiles && allowEdit);
  ui->pPushButton_SaveFiles->setEnabled(hasFiles && allowEdit && !(m_pUI && m_pUI->m_bSetup));

  if (m_bEsclScanning)
  {
    return;
  }

  if (!hasFiles)
  {
    ui->pLabel_QueueSummary->setText("No files selected. Click \"Add Files...\" or \"Scan from Network\".");
    return;
  }

  int totalSourcePages = 0;
  for (size_t i = 0; i < m_files.size(); ++i)
  {
    totalSourcePages += m_files[i].pageCount;
  }

  std::vector<ScanPageItem> queued;
  QString err;
  if (BuildQueuedPages(queued, err))
  {
    ui->pLabel_QueueSummary->setText(
      QString("Selected: %1 file(s), %2 total page(s)  |  Will scan: %3 page(s)")
        .arg((int)m_files.size())
        .arg(totalSourcePages)
        .arg((int)queued.size()));
  }
  else
  {
    ui->pLabel_QueueSummary->setText(
      QString("Selected: %1 file(s), %2 total page(s)  |  %3")
        .arg((int)m_files.size())
        .arg(totalSourcePages)
        .arg(err));
  }
}

void MainForm::InitEsclControls()
{
  m_bEsclInitializing = true;
  m_esclSettings = CEsclClient::loadSettings();

  if (ui->pComboBox_EsclUrl->lineEdit())
  {
    ui->pComboBox_EsclUrl->lineEdit()->setPlaceholderText("e.g. 192.168.1.100 or http://192.168.1.100/eSCL");
  }

  RefreshEsclCombo();

  int srcIdx = m_esclSettings.lastSource;
  if (srcIdx < 0 || srcIdx >= ui->pComboBox_EsclSource->count())
  {
    srcIdx = 0;
  }
  ui->pComboBox_EsclSource->setCurrentIndex(srcIdx);

  int paperIdx = m_esclSettings.lastPaper;
  if (paperIdx < 0 || paperIdx >= ui->pComboBox_EsclPaper->count())
  {
    paperIdx = 0;
  }
  ui->pComboBox_EsclPaper->setCurrentIndex(paperIdx);
  ui->pCheckBox_EsclAutoSend->setChecked(m_esclSettings.autoSend);

  int saveFmtIdx = m_esclSettings.saveFormat;
  if (saveFmtIdx < 0 || saveFmtIdx >= ui->pComboBox_SaveFormat->count())
  {
    saveFmtIdx = SAVE_FMT_JPG;
  }
  ui->pComboBox_SaveFormat->setCurrentIndex(saveFmtIdx);

  int saveModeIdx = m_esclSettings.saveMode;
  if (saveModeIdx < 0 || saveModeIdx >= ui->pComboBox_SaveMode->count())
  {
    saveModeIdx = SAVE_MODE_SINGLE;
  }
  ui->pComboBox_SaveMode->setCurrentIndex(saveModeIdx);
  ui->pCheckBox_AutoLoadLatest->setChecked(m_esclSettings.autoLoadLatest);
  ui->pCheckBox_AutoSaveScans->setChecked(m_esclSettings.autoSaveScans);
  UpdateSaveFolderUi();

  if (m_pUI && m_pUI->m_bSetup)
  {
    ui->pGroupBox_Escl->setEnabled(false);
    ui->pGroupBox_Save->setEnabled(false);
    ui->pPushButton_LoadLatest->setEnabled(false);
  }

  m_bEsclInitializing = false;

  if (m_esclSettings.autoLoadLatest && m_files.empty() && !(m_pUI && m_pUI->m_bSetup))
  {
    LoadLatestFromSaveFolder(true);
  }
}

void MainForm::UpdateSaveFolderUi()
{
  QString folder = QString::fromUtf8(m_esclSettings.saveFolder.c_str()).trimmed();
  ui->pLineEdit_SaveFolder->setText(folder);
  ui->pLineEdit_SaveFolder->setToolTip(folder.isEmpty() ? QString("No folder selected") : folder);
}

bool MainForm::PickSaveFolder()
{
  QString startDir = QString::fromUtf8(m_esclSettings.saveFolder.c_str()).trimmed();
  if (startDir.isEmpty() || !QDir(startDir).exists())
  {
    if (!s_lastPickerDir.empty())
    {
      startDir = QString::fromStdWString(s_lastPickerDir);
    }
    else
    {
      startDir = QDir::homePath();
    }
  }

  QString chosen = QFileDialog::getExistingDirectory(
    this,
    "Select Folder to Save Scanned Files",
    startDir,
    QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
  BringDialogToFront();

  if (chosen.isEmpty())
  {
    return false;
  }

  chosen = QDir::toNativeSeparators(chosen);
  m_esclSettings.saveFolder = chosen.toUtf8().constData();
  CEsclClient::saveSettings(m_esclSettings);
  UpdateSaveFolderUi();
  return true;
}

void MainForm::RefreshEsclCombo()
{
  bool prevInit = m_bEsclInitializing;
  m_bEsclInitializing = true;

  ui->pComboBox_EsclUrl->clear();
  for (size_t i = 0; i < m_esclSettings.scanners.size(); ++i)
  {
    const EsclScannerEntry& entry = m_esclSettings.scanners[i];
    QString url = QString::fromStdString(entry.url);
    QString label = entry.name.empty()
      ? url
      : QString("%1 - %2").arg(QString::fromStdString(entry.name), url);
    ui->pComboBox_EsclUrl->addItem(label, url);
  }

  if (ui->pComboBox_EsclUrl->count() > 0)
  {
    ui->pComboBox_EsclUrl->setCurrentIndex(0);
  }
  else
  {
    ui->pComboBox_EsclUrl->setEditText(QString());
  }

  m_bEsclInitializing = prevInit;
}

std::string MainForm::GetSelectedEsclTarget() const
{
  QString text = ui->pComboBox_EsclUrl->currentText().trimmed();
  if (text.isEmpty())
  {
    return std::string();
  }

  for (int i = 0; i < ui->pComboBox_EsclUrl->count(); ++i)
  {
    if (ui->pComboBox_EsclUrl->itemText(i) == text)
    {
      QString storedUrl = ui->pComboBox_EsclUrl->itemData(i).toString().trimmed();
      if (!storedUrl.isEmpty())
      {
        return storedUrl.toStdString();
      }
    }
  }

  int httpIdx = text.indexOf(" - http://", 0, Qt::CaseInsensitive);
  if (httpIdx >= 0)
  {
    return text.mid(httpIdx + 3).trimmed().toStdString();
  }
  int httpsIdx = text.indexOf(" - https://", 0, Qt::CaseInsensitive);
  if (httpsIdx >= 0)
  {
    return text.mid(httpsIdx + 3).trimmed().toStdString();
  }

  return text.toStdString();
}

void MainForm::SetEsclScanningUiState(bool scanning)
{
  m_bEsclScanning = scanning;
  bool enabled = !scanning;

  ui->pPushButton_AddFiles->setEnabled(enabled);
  ui->pPushButton_LoadLatest->setEnabled(enabled && !(m_pUI && m_pUI->m_bSetup));
  ui->pListWidget_Files->setEnabled(enabled);
  ui->pComboBox_EsclUrl->setEnabled(enabled);
  ui->pComboBox_EsclSource->setEnabled(enabled);
  ui->pComboBox_EsclPaper->setEnabled(enabled);
  ui->pCheckBox_EsclAutoSend->setEnabled(enabled);
  ui->pPushButton_EsclScan->setEnabled(enabled);
  ui->pGroupBox_ScanSettings->setEnabled(enabled);
  ui->pGroupBox_Save->setEnabled(enabled && !(m_pUI && m_pUI->m_bSetup));
  ui->pPushButton_Scan->setEnabled(enabled);

  ui->pPushButton_EsclScan->setText(scanning ? "Scanning..." : "Scan from Network");
  ui->pPushButton_Cancel->setText(scanning ? "Cancel Scan" : "Cancel");
  ui->pPushButton_Cancel->setEnabled(true);

  if (scanning)
  {
    setCursor(Qt::WaitCursor);
  }
  else
  {
    unsetCursor();
  }

  UpdateQueueSummary();
}

void MainForm::StopEsclWorker()
{
  if (m_esclCancel)
  {
    m_esclCancel->cancel();
  }
  if (m_esclThread.joinable())
  {
    m_esclThread.join();
  }
  m_esclCancel.reset();
  m_bEsclScanning = false;
}

void MainForm::HandleEsclScanFinished(const EsclScanResult& result)
{
  if (m_esclThread.joinable())
  {
    m_esclThread.join();
  }
  m_esclCancel.reset();
  SetEsclScanningUiState(false);

  if (result.cancelled)
  {
    ui->pLabel_QueueSummary->setText("Network scan cancelled.");
    BringDialogToFront();
    return;
  }

  if (!result.ok)
  {
    UpdateQueueSummary();
    QMessageBox::warning(this, "Virtual Scanner", QString::fromStdString(result.error));
    BringDialogToFront();
    return;
  }

  CEsclClient::upsertScanner(m_esclSettings, result.makeAndModel, result.resolvedUrl);
  CEsclClient::saveSettings(m_esclSettings);
  RefreshEsclCombo();

  bool addedAny = false;
  for (size_t i = 0; i < result.savedFiles.size(); ++i)
  {
    bool isPdf = false;
    bool isMultiTiff = false;
    int pageCount = CScanner_FreeImage::getFilePageCount(result.savedFiles[i], isPdf, isMultiTiff);
    if (pageCount <= 0)
    {
      continue;
    }

    SelectedFileEntry entry;
    entry.filePath    = result.savedFiles[i];
    entry.pageCount   = pageCount;
    entry.isPdf       = isPdf;
    entry.isMultiTiff = isMultiTiff;
    m_files.push_back(entry);
    addedAny = true;
  }

  RefreshFileList();

  if (!addedAny)
  {
    QMessageBox::warning(this, "Virtual Scanner", "The scanned image could not be loaded.");
    BringDialogToFront();
    return;
  }

  if (ui->pCheckBox_AutoSaveScans->isChecked() && !m_esclSettings.saveFolder.empty())
  {
    SaveQueuedScans(true);
  }

  if (ui->pCheckBox_EsclAutoSend->isChecked())
  {
    on_pPushButton_Scan_clicked(false);
  }
  else
  {
    BringDialogToFront();
  }
}

void MainForm::on_pPushButton_EsclScan_clicked(bool _bChecked)
{
  (void)_bChecked;
  if (m_bEsclScanning)
  {
    return;
  }

  std::string target = GetSelectedEsclTarget();
  if (target.empty())
  {
    QMessageBox::warning(this, "Virtual Scanner",
                         "Enter a scanner IP address or eSCL URL (e.g. 192.168.1.100).");
    ui->pComboBox_EsclUrl->setFocus();
    return;
  }

  EsclScanRequest req;
  req.target = target;
  req.source = (EsclInputSource)ui->pComboBox_EsclSource->currentIndex();
  req.paper  = (EsclPaperSize)ui->pComboBox_EsclPaper->currentIndex();
  req.dpi    = (ui->pComboBox_Resolution->currentIndex() >= 0)
    ? ui->pComboBox_Resolution->currentData().toInt()
    : 200;
  req.pixelType = (ui->pComboBox_ColorMode->currentIndex() >= 0)
    ? ui->pComboBox_ColorMode->currentData().toInt()
    : TWPT_RGB;

  if (m_esclThread.joinable())
  {
    m_esclThread.join();
  }

  std::shared_ptr<EsclCancelToken> cancelToken = std::make_shared<EsclCancelToken>();
  m_esclCancel = cancelToken;

  SetEsclScanningUiState(true);
  ui->pLabel_QueueSummary->setText(QString("Connecting to %1...").arg(QString::fromStdString(target)));

  m_esclThread = std::thread([this, req, cancelToken]() {
    EsclScanResult result = CEsclClient::scan(req, cancelToken, [this](const std::string& msg) {
      QString qMsg = QString::fromStdString(msg);
      QMetaObject::invokeMethod(this, [this, qMsg]() {
        if (m_bEsclScanning)
        {
          ui->pLabel_QueueSummary->setText(qMsg);
        }
      }, Qt::QueuedConnection);
    });

    QMetaObject::invokeMethod(this, [this, result]() {
      HandleEsclScanFinished(result);
    }, Qt::QueuedConnection);
  });
}

void MainForm::on_pComboBox_EsclSource_currentIndexChanged(int _nIndex)
{
  if (m_bEsclInitializing || _nIndex < 0)
  {
    return;
  }
  m_esclSettings.lastSource = _nIndex;
  CEsclClient::saveSettings(m_esclSettings);
}

void MainForm::on_pComboBox_EsclPaper_currentIndexChanged(int _nIndex)
{
  if (m_bEsclInitializing || _nIndex < 0)
  {
    return;
  }
  m_esclSettings.lastPaper = _nIndex;
  CEsclClient::saveSettings(m_esclSettings);
}

void MainForm::on_pCheckBox_EsclAutoSend_toggled(bool _bChecked)
{
  if (m_bEsclInitializing)
  {
    return;
  }
  m_esclSettings.autoSend = _bChecked;
  CEsclClient::saveSettings(m_esclSettings);
}

void MainForm::on_pPushButton_AddFiles_clicked(bool _bChecked)
{
  (void)_bChecked;
  OpenNativeMultiFilePicker();
}

void MainForm::on_pPushButton_LoadLatest_clicked(bool _bChecked)
{
  (void)_bChecked;
  if (m_bEsclScanning)
  {
    return;
  }
  LoadLatestFromSaveFolder(false);
}

void MainForm::on_pPushButton_MoveUp_clicked(bool _bChecked)
{
  (void)_bChecked;
  int row = ui->pListWidget_Files->currentRow();
  if (row > 0 && row < (int)m_files.size())
  {
    std::swap(m_files[(size_t)row], m_files[(size_t)(row - 1)]);
    RefreshFileList();
    ui->pListWidget_Files->setCurrentRow(row - 1);
  }
}

void MainForm::on_pPushButton_MoveDown_clicked(bool _bChecked)
{
  (void)_bChecked;
  int row = ui->pListWidget_Files->currentRow();
  if (row >= 0 && row + 1 < (int)m_files.size())
  {
    std::swap(m_files[(size_t)row], m_files[(size_t)(row + 1)]);
    RefreshFileList();
    ui->pListWidget_Files->setCurrentRow(row + 1);
  }
}

void MainForm::on_pPushButton_RemoveFile_clicked(bool _bChecked)
{
  (void)_bChecked;
  QList<QListWidgetItem*> selected = ui->pListWidget_Files->selectedItems();
  if (selected.isEmpty())
  {
    return;
  }
  std::vector<int> rows;
  for (int i = 0; i < selected.size(); ++i)
  {
    rows.push_back(ui->pListWidget_Files->row(selected[i]));
  }
  std::sort(rows.begin(), rows.end(), std::greater<int>());
  for (size_t i = 0; i < rows.size(); ++i)
  {
    int r = rows[i];
    if (r >= 0 && r < (int)m_files.size())
    {
      m_files.erase(m_files.begin() + r);
    }
  }
  RefreshFileList();
}

void MainForm::on_pPushButton_ClearFiles_clicked(bool _bChecked)
{
  (void)_bChecked;
  m_files.clear();
  RefreshFileList();
}

void MainForm::on_pComboBox_Resolution_activated(int _nIndex)
{
  if (m_pModalRequest || !m_pUI)
  {
    return;
  }
  QVariant val = ui->pComboBox_Resolution->itemData(_nIndex);
  m_pUI->SetCapValueFloat(ICAP_XRESOLUTION, (float)val.toInt());
  m_pUI->SetCapValueFloat(ICAP_YRESOLUTION, (float)val.toInt());
  UpdateControls();
}

void MainForm::on_pComboBox_ColorMode_activated(int _nIndex)
{
  if (m_pModalRequest || !m_pUI)
  {
    return;
  }
  QVariant val = ui->pComboBox_ColorMode->itemData(_nIndex);
  m_pUI->SetCapValueInt(ICAP_PIXELTYPE, val.toInt());
  UpdateControls();
}

void MainForm::on_pComboBox_MultiPageMode_currentIndexChanged(int _nIndex)
{
  bool isCustom = (_nIndex == kModeCustomRange);
  ui->pLabel_PageRange->setEnabled(isCustom);
  ui->pLineEdit_PageRange->setEnabled(isCustom);
  UpdateQueueSummary();
}

void MainForm::on_pLineEdit_PageRange_textChanged(const QString &text)
{
  (void)text;
  UpdateQueueSummary();
}

void MainForm::on_pPushButton_SaveFolder_clicked(bool _bChecked)
{
  (void)_bChecked;
  if (m_bEsclScanning)
  {
    return;
  }
  if (PickSaveFolder())
  {
    ui->pLabel_QueueSummary->setText(
      QString("Save folder set: %1").arg(QString::fromUtf8(m_esclSettings.saveFolder.c_str())));
  }
}

void MainForm::on_pComboBox_SaveFormat_currentIndexChanged(int _nIndex)
{
  if (m_bEsclInitializing || _nIndex < SAVE_FMT_JPG || _nIndex > SAVE_FMT_PDF)
  {
    return;
  }
  m_esclSettings.saveFormat = _nIndex;
  CEsclClient::saveSettings(m_esclSettings);
}

void MainForm::on_pComboBox_SaveMode_currentIndexChanged(int _nIndex)
{
  if (m_bEsclInitializing || _nIndex < SAVE_MODE_SINGLE || _nIndex > SAVE_MODE_DOUBLE)
  {
    return;
  }
  m_esclSettings.saveMode = _nIndex;
  CEsclClient::saveSettings(m_esclSettings);
}

void MainForm::on_pCheckBox_AutoLoadLatest_toggled(bool _bChecked)
{
  if (m_bEsclInitializing)
  {
    return;
  }
  m_esclSettings.autoLoadLatest = _bChecked;
  CEsclClient::saveSettings(m_esclSettings);
}

void MainForm::on_pCheckBox_AutoSaveScans_toggled(bool _bChecked)
{
  if (m_bEsclInitializing)
  {
    return;
  }
  m_esclSettings.autoSaveScans = _bChecked;
  CEsclClient::saveSettings(m_esclSettings);
}

bool MainForm::LoadLatestFromSaveFolder(bool silent)
{
  QString folder = QString::fromUtf8(m_esclSettings.saveFolder.c_str()).trimmed();
  if (folder.isEmpty())
  {
    if (silent)
    {
      return false;
    }
    if (!PickSaveFolder())
    {
      return false;
    }
    folder = QString::fromUtf8(m_esclSettings.saveFolder.c_str()).trimmed();
  }

  QDir dir(folder);
  if (!dir.exists())
  {
    if (!silent)
    {
      QMessageBox::warning(this, "Virtual Scanner",
                           QString("Save folder does not exist:\n%1").arg(folder));
    }
    return false;
  }

  // Find newest supported scan file in folder by modification time
  QFileInfoList entries = dir.entryInfoList(QDir::Files | QDir::NoDotAndDotDot, QDir::Time);
  QString newestFilePath;
  qint64 newestMtimeMs = 0;
  for (int i = 0; i < entries.size(); ++i)
  {
    const QFileInfo& fi = entries[i];
    if (!isSupportedScanExtension(fi.suffix()))
    {
      continue;
    }
    newestFilePath = QDir::toNativeSeparators(fi.absoluteFilePath());
    newestMtimeMs = fi.lastModified().toMSecsSinceEpoch();
    break;
  }

  std::vector<std::wstring> manifestPaths;
  qint64 manifestMtimeMs = 0;
  bool hasManifest = readLatestScanManifest(dir, manifestPaths, manifestMtimeMs);

  std::vector<std::wstring> targetPaths;
  if (hasManifest && (newestFilePath.isEmpty() || newestMtimeMs <= manifestMtimeMs + 2000))
  {
    targetPaths = manifestPaths;
  }
  else if (!newestFilePath.isEmpty())
  {
    targetPaths.push_back(newestFilePath.toStdWString());
  }

  if (targetPaths.empty())
  {
    if (!silent)
    {
      QMessageBox::information(this, "Virtual Scanner",
                               QString("No PDF or image scans found in:\n%1").arg(folder));
    }
    return false;
  }

  std::vector<SelectedFileEntry> loaded;
  QStringList loadedNames;
  for (size_t i = 0; i < targetPaths.size(); ++i)
  {
    bool isPdf = false;
    bool isMultiTiff = false;
    int pageCount = CScanner_FreeImage::getFilePageCount(targetPaths[i], isPdf, isMultiTiff);
    if (pageCount <= 0)
    {
      continue;
    }
    SelectedFileEntry entry;
    entry.filePath    = targetPaths[i];
    entry.pageCount   = pageCount;
    entry.isPdf       = isPdf;
    entry.isMultiTiff = isMultiTiff;
    loaded.push_back(entry);
    loadedNames << baseFileName(targetPaths[i]);
  }

  if (loaded.empty())
  {
    if (!silent)
    {
      QMessageBox::warning(this, "Virtual Scanner", "Could not open the latest file(s) from the save folder.");
    }
    return false;
  }

  m_files = loaded;
  RefreshFileList();
  ui->pLabel_QueueSummary->setText(
    QString("Loaded latest (%1): %2").arg((int)loaded.size()).arg(loadedNames.join(", ")));
  return true;
}

void MainForm::on_pPushButton_SaveFiles_clicked(bool _bChecked)
{
  (void)_bChecked;
  SaveQueuedScans(false);
}

bool MainForm::SaveQueuedScans(bool silent)
{
  if (m_bEsclScanning)
  {
    return false;
  }

  std::vector<ScanPageItem> queuedPages;
  QString err;
  if (!BuildQueuedPages(queuedPages, err))
  {
    if (!silent)
    {
      QMessageBox::warning(this, "Virtual Scanner", err);
    }
    return false;
  }

  QString folder = QString::fromUtf8(m_esclSettings.saveFolder.c_str()).trimmed();
  if (folder.isEmpty())
  {
    if (silent || !PickSaveFolder())
    {
      return false;
    }
    folder = QString::fromUtf8(m_esclSettings.saveFolder.c_str()).trimmed();
  }

  QDir outDir(folder);
  if (!outDir.exists() && !outDir.mkpath("."))
  {
    if (silent)
    {
      return false;
    }
    QMessageBox::warning(this, "Virtual Scanner",
                         QString("Could not access or create save folder:\n%1").arg(folder));
    if (!PickSaveFolder())
    {
      return false;
    }
    folder = QString::fromUtf8(m_esclSettings.saveFolder.c_str()).trimmed();
    outDir = QDir(folder);
    if (!outDir.exists() && !outDir.mkpath("."))
    {
      QMessageBox::warning(this, "Virtual Scanner",
                           QString("Could not access or create save folder:\n%1").arg(folder));
      return false;
    }
  }

  SaveImageFormat fmt = (SaveImageFormat)ui->pComboBox_SaveFormat->currentIndex();
  SavePageMode mode = (SavePageMode)ui->pComboBox_SaveMode->currentIndex();
  int dpi = (ui->pComboBox_Resolution->currentIndex() >= 0)
    ? ui->pComboBox_Resolution->currentData().toInt()
    : 200;
  if (dpi < 100) dpi = 200;

  setCursor(Qt::WaitCursor);
  ui->pPushButton_SaveFiles->setEnabled(false);

  QString stamp = QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss");
  QString basePrefix = "scan_" + stamp;
  QStringList savedNames;
  QString saveError;

  // Lossless fast-path: copying a single unmodified PDF when no combining is requested
  bool canCopyPdfDirect = false;
  if (fmt == SAVE_FMT_PDF &&
      m_files.size() == 1 &&
      m_files[0].isPdf &&
      queuedPages.size() == (size_t)m_files[0].pageCount &&
      (mode == SAVE_MODE_DOUBLE || m_files[0].pageCount == 1))
  {
    canCopyPdfDirect = true;
    for (size_t i = 0; i < queuedPages.size(); ++i)
    {
      if (queuedPages[i].filePath != m_files[0].filePath || queuedPages[i].pageIndex != (int)i)
      {
        canCopyPdfDirect = false;
        break;
      }
    }
  }

  if (canCopyPdfDirect)
  {
    QString outPath = makeUniqueFilePath(outDir, basePrefix, "pdf");
    if (QFile::copy(QString::fromStdWString(m_files[0].filePath), outPath))
    {
      savedNames << QFileInfo(outPath).fileName();
    }
    else
    {
      saveError = QString("Failed to copy PDF to:\n%1").arg(outPath);
    }
  }
  else
  {
    std::vector<QImage> renderedPages;
    renderedPages.reserve(queuedPages.size());
    for (size_t i = 0; i < queuedPages.size(); ++i)
    {
      QImage img = loadScanPageToQImage(queuedPages[i], (float)dpi);
      if (img.isNull())
      {
        saveError = QString("Failed to load page %1 (%2) for saving.")
          .arg((int)i + 1)
          .arg(baseFileName(queuedPages[i].filePath));
        break;
      }
      renderedPages.push_back(img);
    }

    if (saveError.isEmpty() && !renderedPages.empty())
    {
      if (fmt == SAVE_FMT_PDF)
      {
        std::vector<QImage> pdfPages;
        if (mode == SAVE_MODE_SINGLE && renderedPages.size() > 1)
        {
          QImage combined = combineImagesVertically(renderedPages);
          if (combined.isNull())
          {
            saveError = "Failed to combine pages into a single PDF page.";
          }
          else
          {
            pdfPages.push_back(combined);
          }
        }
        else
        {
          pdfPages = renderedPages;
        }

        if (saveError.isEmpty())
        {
          QString outPath = makeUniqueFilePath(outDir, basePrefix, "pdf");
          if (saveImagesToPdf(pdfPages, outPath, dpi))
          {
            savedNames << QFileInfo(outPath).fileName();
          }
          else
          {
            saveError = QString("Failed to write PDF file:\n%1").arg(outPath);
          }
        }
      }
      else
      {
        QString ext = (fmt == SAVE_FMT_PNG) ? "png" : "jpg";
        if (mode == SAVE_MODE_SINGLE && renderedPages.size() > 1)
        {
          QImage combined = combineImagesVertically(renderedPages);
          if (combined.isNull())
          {
            saveError = "Failed to combine pages into a single image.";
          }
          else
          {
            QString outPath = makeUniqueFilePath(outDir, basePrefix, ext);
            if (saveQImageToFile(combined, outPath, fmt))
            {
              savedNames << QFileInfo(outPath).fileName();
            }
            else
            {
              saveError = QString("Failed to save image:\n%1").arg(outPath);
            }
          }
        }
        else
        {
          for (size_t i = 0; i < renderedPages.size(); ++i)
          {
            QString nameBase = (renderedPages.size() == 1)
              ? basePrefix
              : QString("%1_p%2").arg(basePrefix).arg((int)i + 1);
            QString outPath = makeUniqueFilePath(outDir, nameBase, ext);
            if (!saveQImageToFile(renderedPages[i], outPath, fmt))
            {
              saveError = QString("Failed to save image:\n%1").arg(outPath);
              break;
            }
            savedNames << QFileInfo(outPath).fileName();
          }
        }
      }
    }
  }

  unsetCursor();
  ui->pPushButton_SaveFiles->setEnabled(!m_files.empty() && !m_bEsclScanning && !(m_pUI && m_pUI->m_bSetup));

  if (!saveError.isEmpty())
  {
    if (!silent)
    {
      QMessageBox::warning(this, "Virtual Scanner", saveError);
      BringDialogToFront();
    }
    return false;
  }

  writeLatestScanManifest(outDir, savedNames);
  ui->pLabel_QueueSummary->setText(
    QString("Saved %1 to %2").arg(savedNames.join(", "), folder));
  return true;
}

void MainForm::on_pPushButton_Scan_clicked(bool _bChecked)
{
  (void)_bChecked;
  if (m_bEsclScanning)
  {
    return;
  }

  if (!m_pModalRequest && m_pUI && m_pUI->m_bSetup)
  {
    m_bScanStarted = true;
    m_pUI->Save();
    return;
  }

  if (m_files.empty())
  {
    if (!OpenNativeMultiFilePicker())
    {
      return;
    }
  }

  std::vector<ScanPageItem> queuedPages;
  QString err;
  if (!BuildQueuedPages(queuedPages, err))
  {
    QMessageBox::warning(this, "Virtual Scanner", err);
    return;
  }

  if (m_pModalRequest)
  {
    m_pModalRequest->selectedPages = queuedPages;
    if (ui->pComboBox_Resolution->currentIndex() >= 0)
    {
      m_pModalRequest->selectedDpi = (float)ui->pComboBox_Resolution->currentData().toInt();
    }
    if (ui->pComboBox_ColorMode->currentIndex() >= 0)
    {
      m_pModalRequest->selectedPixelType = ui->pComboBox_ColorMode->currentData().toInt();
    }
    m_pModalRequest->accepted = true;
    m_bScanStarted = true;
    accept();
    return;
  }

  if (!m_pUI)
  {
    return;
  }

  // Ensure ADF is enabled when transferring multiple pages
  m_pUI->SetCapValueInt(CAP_FEEDERENABLED, (queuedPages.size() > 1) ? 1 : 0);
  m_pUI->m_pDS->SetSelectedPages(queuedPages);

  m_bScanStarted = true;
  ui->pPushButton_Scan->setEnabled(false);
  ui->pPushButton_AddFiles->setEnabled(false);
  ui->pPushButton_EsclScan->setEnabled(false);
  m_pUI->Scan();

  if (!m_pUI->m_bScanning)
  {
    m_bScanStarted = false;
    ui->pPushButton_Scan->setEnabled(true);
    ui->pPushButton_AddFiles->setEnabled(true);
    ui->pPushButton_EsclScan->setEnabled(true);
    QMessageBox::warning(this, "Virtual Scanner", "Failed to prepare the selected page for scanning.");
  }
}

void MainForm::on_pPushButton_Cancel_clicked(bool _bChecked)
{
  (void)_bChecked;
  if (m_bEsclScanning)
  {
    if (m_esclCancel)
    {
      m_esclCancel->cancel();
    }
    ui->pLabel_QueueSummary->setText("Cancelling network scan...");
    ui->pPushButton_Cancel->setEnabled(false);
    return;
  }

  if (m_pModalRequest)
  {
    m_pModalRequest->accepted = false;
    reject();
    return;
  }
  QEvent *pQEvent = new QEvent(QEvent::Close);
  qApp->postEvent(this, pQEvent);
}

void MainForm::closeEvent(QCloseEvent *evClose)
{
  StopEsclWorker();

  if (m_pModalRequest)
  {
    if (!m_bScanStarted)
    {
      m_pModalRequest->accepted = false;
    }
    evClose->accept();
    return;
  }

  if (!m_bScanStarted && m_pUI)
  {
    m_pUI->m_pDS->ClearSelectedPages();
    m_pUI->Cancel();
  }
  evClose->setAccepted(false);
}

void MainForm::hideEvent(QHideEvent *evHide)
{
  QDialog::hideEvent(evHide);
}

void MainForm::PopulateModalControls()
{
  ui->pComboBox_ColorMode->clear();
  if (m_pModalRequest && !m_pModalRequest->validPixelTypes.empty())
  {
    for (unsigned int i = 0; i < m_pModalRequest->validPixelTypes.size(); i++)
    {
      int val = m_pModalRequest->validPixelTypes.at(i);
      switch (val)
      {
        case TWPT_BW:
          ui->pComboBox_ColorMode->addItem("Black and White", val);
          break;
        case TWPT_GRAY:
          ui->pComboBox_ColorMode->addItem("Grayscale", val);
          break;
        case TWPT_RGB:
          ui->pComboBox_ColorMode->addItem("Color", val);
          break;
        default:
          continue;
      }
      if ((int)i == m_pModalRequest->currentPixelTypeIndex)
      {
        ui->pComboBox_ColorMode->setCurrentIndex(ui->pComboBox_ColorMode->count() - 1);
      }
    }
  }
  else
  {
    ui->pComboBox_ColorMode->addItem("Black and White", TWPT_BW);
    ui->pComboBox_ColorMode->addItem("Grayscale", TWPT_GRAY);
    ui->pComboBox_ColorMode->addItem("Color", TWPT_RGB);
    ui->pComboBox_ColorMode->setCurrentIndex(2);
  }

  ui->pComboBox_Resolution->clear();
  if (m_pModalRequest && !m_pModalRequest->validResolutions.empty())
  {
    for (unsigned int i = 0; i < m_pModalRequest->validResolutions.size(); i++)
    {
      int dpi = (int)m_pModalRequest->validResolutions.at(i);
      ui->pComboBox_Resolution->addItem(QString("%1 DPI").arg(dpi), dpi);
      if ((int)i == m_pModalRequest->currentResolutionIndex)
      {
        ui->pComboBox_Resolution->setCurrentIndex(ui->pComboBox_Resolution->count() - 1);
      }
    }
  }
  else
  {
    const int defaultDpis[] = { 100, 150, 200, 300, 600 };
    for (size_t i = 0; i < sizeof(defaultDpis) / sizeof(defaultDpis[0]); ++i)
    {
      ui->pComboBox_Resolution->addItem(QString("%1 DPI").arg(defaultDpis[i]), defaultDpis[i]);
    }
    ui->pComboBox_Resolution->setCurrentIndex(2); // 200 DPI
  }
}

void MainForm::UpdateControls()
{
  if (!m_pUI)
  {
    return;
  }
  ui->pComboBox_ColorMode->clear();
  int nCapIndex = m_pUI->GetCurrentCapIndex(ICAP_PIXELTYPE);
  const IntVector* lstCapValues = m_pUI->GetValidCap(ICAP_PIXELTYPE);
  if (lstCapValues)
  {
    for (unsigned int i = 0; i < lstCapValues->size(); i++)
    {
      switch (lstCapValues->at(i))
      {
        case TWPT_BW:
          ui->pComboBox_ColorMode->addItem("Black and White", lstCapValues->at(i));
          break;
        case TWPT_GRAY:
          ui->pComboBox_ColorMode->addItem("Grayscale", lstCapValues->at(i));
          break;
        case TWPT_RGB:
          ui->pComboBox_ColorMode->addItem("Color", lstCapValues->at(i));
          break;
        default:
          continue;
      }
      if ((int)i == nCapIndex)
      {
        ui->pComboBox_ColorMode->setCurrentIndex(ui->pComboBox_ColorMode->count() - 1);
      }
    }
  }

  ui->pComboBox_Resolution->clear();
  nCapIndex = m_pUI->GetCurrentCapIndex(ICAP_XRESOLUTION);
  const FloatVector *lstCapValuesFlt = m_pUI->GetValidCapFloat(ICAP_XRESOLUTION);
  if (lstCapValuesFlt)
  {
    for (unsigned int i = 0; i < lstCapValuesFlt->size(); i++)
    {
      int dpi = (int)lstCapValuesFlt->at(i);
      ui->pComboBox_Resolution->addItem(QString("%1 DPI").arg(dpi), dpi);
      if ((int)i == nCapIndex)
      {
        ui->pComboBox_Resolution->setCurrentIndex(ui->pComboBox_Resolution->count() - 1);
      }
    }
  }
}
