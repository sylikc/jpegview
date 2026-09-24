#include "StdAfx.h"
#include "FileList.h"
#include "SettingsProvider.h"
#include "Helpers.h"
#include "DirectoryWatcher.h"
#include "Shlwapi.h"
#include <process.h>

///////////////////////////////////////////////////////////////////////////////////
// Helpers
///////////////////////////////////////////////////////////////////////////////////

// static initializers
Helpers::ESorting CFileDesc::sm_eSorting = Helpers::FS_LastModTime;
bool CFileDesc::sm_bSortAscending = true;
Helpers::ENavigationMode CFileList::sm_eMode = Helpers::NM_LoopDirectory;

// Helper to add the current file of filefind object to the list
static void AddToFileList(std::list<CFileDesc> & fileList, CFindFile & fileFind, LPCTSTR expectedExtension) {
	if (!fileFind.IsDirectory()) {
		if (expectedExtension != NULL) {
			// compare if the extension is the expected extension
			// this is required because a strange behavior of CFindFile: If searching for "*.tif", .tiff files are also found
			CString fileName = fileFind.GetFileName();
			int lastDot = fileName.ReverseFind(_T('.'));
			if (_tcsicmp(((LPCTSTR)fileName) + lastDot + 1, expectedExtension) != 0) {
				return;
			}
		}
		FILETIME lastWriteTime, creationTime;
		fileFind.GetLastWriteTime(&lastWriteTime);
		fileFind.GetCreationTime(&creationTime);
		CFileDesc thisFile(fileFind.GetFilePath(), &lastWriteTime, &creationTime, fileFind.GetFileSize());
		fileList.push_back(thisFile);
	}
}

static bool s_bUseLogicalStringCompare = true;
static bool s_bUseLogicalStringCompareValid = false;

// Used by method below
static bool IsNoLogicalStrCmpSetInRegistryHive(HKEY hKeyRoot) {
	HKEY key;
	if (RegOpenKeyEx(hKeyRoot, _T("Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer"), 0, KEY_READ, &key) == ERROR_SUCCESS) {
		DWORD value;
		DWORD size = sizeof(DWORD);
		DWORD type;
		if (RegQueryValueEx(key, _T("NoStrCmpLogical"), NULL, &type, (LPBYTE)&value, &size) == ERROR_SUCCESS) {
			if (type == REG_DWORD) {
				RegCloseKey(key);
				return value == 1;
			}
		}
		RegCloseKey(key);
	}
	return false;
}

// Queries the registry if logical string comparing (file9.txt before file10.txt) shall be used.
// This is default in Windows XP and later.
static bool UseLogicalStringCompare() {
	if (!s_bUseLogicalStringCompareValid) {
		s_bUseLogicalStringCompareValid = true;
		s_bUseLogicalStringCompare = !(IsNoLogicalStrCmpSetInRegistryHive(HKEY_LOCAL_MACHINE) || 
			IsNoLogicalStrCmpSetInRegistryHive(HKEY_CURRENT_USER));
	}
	return s_bUseLogicalStringCompare;
}

///////////////////////////////////////////////////////////////////////////////////
// CFileDesc
///////////////////////////////////////////////////////////////////////////////////

CFileDesc::CFileDesc(const CString & sName, const FILETIME* lastModTime, const FILETIME* creationTime, __int64 fileSize) {
	m_sName = sName;
	m_sTitle = (LPCTSTR)m_sName + sName.ReverseFind(_T('\\')) + 1;
	memcpy(&m_lastModTime, lastModTime, sizeof(FILETIME));
	memcpy(&m_creationTime, creationTime, sizeof(FILETIME));
	m_nRandomOrderNumber = rand();
	m_fileSize = fileSize;
}

bool CFileDesc::SortAscending(const CFileDesc& other) const {
	if (sm_eSorting == Helpers::FS_CreationTime || sm_eSorting == Helpers::FS_LastModTime) {
		const FILETIME* pTime = (sm_eSorting == Helpers::FS_LastModTime) ? &m_lastModTime : &m_creationTime;
		const FILETIME* pTimeOther = (sm_eSorting == Helpers::FS_LastModTime) ? &(other.m_lastModTime) : &(other.m_creationTime);
		if (pTime->dwHighDateTime < pTimeOther->dwHighDateTime) {
			return true;
		} else if (pTime->dwHighDateTime > pTimeOther->dwHighDateTime) {
			return false;
		} else {
			return pTime->dwLowDateTime < pTimeOther->dwLowDateTime;
		}
	} else if (sm_eSorting == Helpers::FS_Random) {
		return m_nRandomOrderNumber < other.m_nRandomOrderNumber;
	} else if (sm_eSorting == Helpers::FS_FileSize) {
		return m_fileSize < other.m_fileSize;
	} else {
		if (UseLogicalStringCompare()) {
			// If the filename contains numbers, we want to sort the files
			// according to the numbers to place 'File9' before 'File10'
			return StrCmpLogicalW(m_sTitle, other.m_sTitle) < 0;
		} else {
			return _tcsicoll(m_sTitle, other.m_sTitle) < 0;
		}
	}
}

bool CFileDesc::operator < (const CFileDesc& other) const {
	return SortAscending(other) ^ (!sm_bSortAscending);
}


void CFileDesc::SetName(LPCTSTR sNewName) {
	m_sName = sNewName;
	m_sTitle = (LPCTSTR)m_sName + m_sName.ReverseFind(_T('\\')) + 1;
}

void CFileDesc::SetModificationDate(const FILETIME& lastModDate) {
	memcpy(&m_lastModTime, &lastModDate, sizeof(FILETIME));
}

///////////////////////////////////////////////////////////////////////////////////
// Public interface
///////////////////////////////////////////////////////////////////////////////////

// image file types supported internally (there are additional endings for RAW and WIC - these come from INI file)
// NOTE: when adding more supported filetypes, update installer to add another extension for "SupportedTypes"
static const int cnNumEndingsInternal = 17;
static const TCHAR* csFileEndingsInternal[cnNumEndingsInternal] = {_T("jpg"), _T("jpeg"), _T("jfif"), _T("bmp"), _T("png"),
	_T("tif"), _T("tiff"), _T("gif"), _T("webp"), _T("jxl"), _T("avif"), _T("heif"), _T("heic"), _T("tga"), _T("qoi"), _T("psd"), _T("psb") };
// supported camera RAW formats
static const TCHAR* csFileEndingsRAW = _T("*.pef;*.dng;*.crw;*.nef;*.cr2;*.mrw;*.rw2;*.orf;*.x3f;*.arw;*.kdc;*.nrw;*.dcr;*.sr2;*.raf");


static const int MAX_ENDINGS = 48;
static int nNumEndings;
static LPCTSTR* sFileEndings;

__declspec(dllimport) bool __stdcall WICPresent(void);

// Check if Windows Image Codecs library is present
static bool WICPresentGuarded(void) {
	try {
		return WICPresent();
	} catch (...) {
		return false;
	}
}

// Parses a semicolon separated list of file endings of the form "*.nef;*.cr2;*.dng"
static void ParseAndAddFileEndings(LPCTSTR sEndings) {
	if (_tcslen(sEndings) > 2) {
		LPTSTR buffer = new TCHAR[_tcslen(sEndings) + 1]; // this buffer will not be freed deliberately!
		_tcscpy(buffer, sEndings);
		LPTSTR sStart = buffer, sCurrent = buffer;
		while (*sCurrent != 0 && nNumEndings < MAX_ENDINGS) {
			while (*sCurrent != 0 && *sCurrent != _T(';')) {
				sCurrent++;
			}
			if (*sCurrent == _T(';')) {
				*sCurrent = 0;
				sCurrent++;
			}
			if (_tcslen(sStart) > 2) {
				sFileEndings[nNumEndings++] = sStart + 2;
			}
			sStart = sCurrent;
		}
	}
}

// Gets all supported file endings, including the ones from WIC.
// The length of the returned list is nNumEndings
static LPCTSTR* GetSupportedFileEndingList() {
	if (sFileEndings == NULL) {
		sFileEndings = new LPCTSTR[MAX_ENDINGS];
		for (nNumEndings = 0; nNumEndings < cnNumEndingsInternal; nNumEndings++) {
			sFileEndings[nNumEndings] = csFileEndingsInternal[nNumEndings];
		}

		LPCTSTR sFileEndingsWIC = CSettingsProvider::This().FilesProcessedByWIC();
		if (_tcslen(sFileEndingsWIC) > 2 && WICPresentGuarded()) {
			ParseAndAddFileEndings(sFileEndingsWIC);
		}
		ParseAndAddFileEndings(CSettingsProvider::This().FileEndingsRAW());
	}
	return sFileEndings;
}

// sEnding must already be lower-case, without the leading dot
static bool IsSupportedEnding(const CString& sEnding) {
	GetSupportedFileEndingList();
	for (int i = 0; i < nNumEndings; i++) {
		if (sEnding == sFileEndings[i]) {
			return true;
		}
	}
	return false;
}

// Collect all supported image files in sDirectory into fileList (sorted).
// Does not touch CFileList state - safe to run on a worker thread.
static void CollectImageFiles(const CString& sDirectory, std::list<CFileDesc>& fileList) {
	fileList.clear();
	if (sDirectory.IsEmpty()) {
		return;
	}

	// Single directory enumeration filtered by the supported-ending set.
	// Previously each extension issued its own FindFile("*.ext") pass
	// (up to ~48 scans of the same directory).
	CFindFile fileFind;
	if (fileFind.FindFile(sDirectory + _T("\\*"))) {
		do {
			if (fileFind.IsDirectory()) {
				continue;
			}
			CString fileName = fileFind.GetFileName();
			int lastDot = fileName.ReverseFind(_T('.'));
			if (lastDot < 0) {
				continue;
			}
			CString sEnding = fileName.Mid(lastDot + 1);
			sEnding.MakeLower();
			if (!IsSupportedEnding(sEnding)) {
				continue;
			}
			FILETIME lastWriteTime, creationTime;
			fileFind.GetLastWriteTime(&lastWriteTime);
			fileFind.GetCreationTime(&creationTime);
			CFileDesc thisFile(fileFind.GetFilePath(), &lastWriteTime, &creationTime, fileFind.GetFileSize());
			fileList.push_back(thisFile);
		} while (fileFind.FindNextFile());
	}

	fileList.sort();
}

CFileList::CFileList(const CString & sInitialFile, CDirectoryWatcher & directoryWatcher,
	Helpers::ESorting eInitialSorting, bool isSortedAscending, bool bWrapAroundFolder, int nLevel, bool forceSorting)
	: m_directoryWatcher(directoryWatcher) {

	CFileDesc::SetSorting(eInitialSorting, isSortedAscending);
	m_bDeleteHistory = true;
	m_bWrapAroundFolder = bWrapAroundFolder;
	m_sInitialFile = sInitialFile;
	m_nLevel = nLevel;
	m_next = m_prev = NULL;
	m_hScanThread = NULL;
	m_pScanResult = NULL;
	m_hScanDone = ::CreateEvent(NULL, TRUE, TRUE, NULL); // initially signaled = no scan pending
	m_hScanAbort = ::CreateEvent(NULL, TRUE, FALSE, NULL);
	int nPos = sInitialFile.ReverseFind(_T('\\'));
	m_sDirectory = (nPos > 0) ? sInitialFile.Left(nPos) : _T(""); // the backslash is stripped away!
	nPos = sInitialFile.ReverseFind(_T('.'));
	bool bIsDirectory = (::GetFileAttributes(sInitialFile) & FILE_ATTRIBUTE_DIRECTORY) != 0;
	CString sExtensionInitialFile = (nPos > 0) ? sInitialFile.Right(sInitialFile.GetLength()-nPos-1) : _T("");
	sExtensionInitialFile.MakeLower();
	bool bImageFile = !bIsDirectory && IsImageFile(sExtensionInitialFile);
	if (!bIsDirectory && !bImageFile && !sExtensionInitialFile.IsEmpty() && _tcsstr(csFileEndingsRAW, _T("*.") + sExtensionInitialFile) != NULL) {
		// initial file is a supported camera raw file but was excluded in INI file - add temporarily to file ending list
		ParseAndAddFileEndings(_T("*.") + sExtensionInitialFile);
		CSettingsProvider::This().AddTemporaryRAWFileEnding(sExtensionInitialFile);
		bImageFile = true;
	}
	m_bIsSlideShowList = !bIsDirectory && !bImageFile && TryReadingSlideShowList(sInitialFile);
	m_nMarkedIndexShow = -1;

	m_directoryWatcher.SetCurrentDirectory(m_sDirectory);

	if (!m_bIsSlideShowList) {
		if (bImageFile) {
			// Fast path: seed with just the opened file so the first image can load
			// immediately, then scan the rest of the folder in the background.
			CFindFile fileFind;
			if (fileFind.FindFile(sInitialFile)) {
				AddToFileList(m_fileList, fileFind, NULL);
			}
			m_iter = m_iterStart = m_fileList.begin();
			StartAsyncScan(sInitialFile);
		} else if (bIsDirectory) {
			// Directory open needs at least one entry before returning to the UI
			StartAsyncScan(NULL);
			EnsureFileListReady();
			m_iter = FindFile(sInitialFile);
			m_iterStart = bWrapAroundFolder ? m_iter : m_fileList.begin();
		} else {
			// neither image file nor directory nor list of file names - try to read anyway but normally will fail
			CFindFile fileFind;
			if (fileFind.FindFile(sInitialFile)) {
				AddToFileList(m_fileList, fileFind, NULL);
			}
			m_iter = m_iterStart = m_fileList.begin();
		}
	} else {
		sm_eMode = Helpers::NM_LoopDirectory;
		if (forceSorting) m_fileList.sort();
		m_iter = m_iterStart = m_fileList.begin();
	}
}

CFileList::~CFileList() {
	AbortAsyncScan();
	if (m_hScanDone != NULL) {
		::CloseHandle(m_hScanDone);
		m_hScanDone = NULL;
	}
	if (m_hScanAbort != NULL) {
		::CloseHandle(m_hScanAbort);
		m_hScanAbort = NULL;
	}
	if (m_bDeleteHistory) {
		DeleteHistory();
	}
	m_fileList.clear();
}

CString CFileList::GetSupportedFileEndings() {
	LPCTSTR* allFileEndings = GetSupportedFileEndingList();
	CString sList;
	for (int i = 0; i < nNumEndings; i++) {
		sList += _T("*.");
		sList += allFileEndings[i];
		if (i+1 < nNumEndings) sList += _T(";");
	}
	return sList;
}

void CFileList::Reload(LPCTSTR sFileName, bool clearForwardHistory) {
	EnsureFileListReady();
	LPCTSTR sCurrent = sFileName;
	if (sCurrent == NULL) {
		sCurrent = Current();
		if (sCurrent == NULL) {
			m_fileList.clear();
			return;
		}
	}

	CString sCurrentFile = sCurrent;

	if (clearForwardHistory) {
		// delete the chain of CFileLists forward
		CFileList* pFileList = this->m_next;
		while (pFileList != NULL && pFileList->m_prev != NULL) {
			CFileList* thisList = pFileList;
			pFileList = pFileList->m_next;
			thisList->m_bDeleteHistory = false;
			delete thisList;
		}
		m_next = NULL;
	}

	if (!m_bIsSlideShowList) {
		// Rebuild synchronously so callers (delete, save, directory watcher) can rely
		// on an up-to-date list immediately after Reload() returns.
		AbortAsyncScan();
		FindFiles();
		m_iterStart = m_bWrapAroundFolder ? FindFile(m_sInitialFile) : m_fileList.begin();
		m_iter = FindFile(sCurrentFile); // go again to current file
	} else {
		VerifyFiles(); // maybe some of the files got deleted or moved
		m_iterStart = m_fileList.begin();
		m_iter = FindFile(sCurrentFile); // go again to current file
	}
}

bool CFileList::CurrentFileExists() const {
	if (Current() != NULL) {
		return ::GetFileAttributes(Current()) != INVALID_FILE_ATTRIBUTES;
	}
	return false;
}

bool CFileList::DriveHasRecycleBin(LPCTSTR filePath) {
	TCHAR driveLetter[3];
	if (_tcslen(filePath) < 3) return false;
	driveLetter[0] = filePath[0];
	driveLetter[1] = filePath[1];
	driveLetter[2] = 0;

	if (driveLetter[0] == _T('\\') && driveLetter[1] == _T('\\')) return false; // remote drive, no recycle bin

	CString recycleBin = CString((LPCTSTR(driveLetter))) + _T("\\$Recycle.Bin\\");

	DWORD attributes = ::GetFileAttributes(recycleBin);
	if (attributes == INVALID_FILE_ATTRIBUTES) return false;
	if (attributes & FILE_ATTRIBUTE_DIRECTORY) return true; // this is a directory!

	return false; // this is not a directory!
}

bool CFileList::DeleteFile(LPCTSTR fileNameWithPath) const {
	if (fileNameWithPath != NULL) {
		// append a double null character
		TCHAR fileName[MAX_PATH + 1];
		_tcscpy(fileName, fileNameWithPath);
		fileName[_tcslen(fileName) + 1] = 0;

		SHFILEOPSTRUCT fileOp{ 0 };
		fileOp.hwnd = NULL;
		fileOp.wFunc = FO_DELETE;
		fileOp.pFrom = fileName;
		fileOp.pTo = NULL;
		fileOp.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION;
		fileOp.hNameMappings = NULL;
		if (::SHFileOperation(&fileOp) == 0 && !fileOp.fAnyOperationsAborted) {
			return true;
		}
	}
	return false;
}

void CFileList::FileHasRenamed(LPCTSTR sOldFileName, LPCTSTR sNewFileName) {
	EnsureFileListReady();
	if (_tcsicmp(sOldFileName, m_sInitialFile) == 0) {
		m_sInitialFile = sNewFileName;
	}
	std::list<CFileDesc>::iterator iter;
	for (iter = m_fileList.begin( ); iter != m_fileList.end( ); iter++ ) {
		if (_tcsicmp(sOldFileName, iter->GetName()) == 0) {
			iter->SetName(sNewFileName);
		}
	}
}

void CFileList::ModificationTimeChanged() {
	if (m_iter != m_fileList.end()) {
		LPCTSTR sName = m_iter->GetName();
		HANDLE hFile = ::CreateFile(sName, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
		if (hFile != NULL) {
			FILETIME lastModTime;
			if (::GetFileTime(hFile, NULL, NULL, &lastModTime)) {
				m_iter->SetModificationDate(lastModTime);
			}
			::CloseHandle(hFile);
		}
	}
}

CFileList* CFileList::Next() {
	EnsureFileListReady();
	m_nMarkedIndexShow = -1;
	if (m_fileList.size() > 0) {
		std::list<CFileDesc>::iterator iterTemp = m_iter;
		if (iterTemp == m_fileList.end())
			return this;
		iterTemp++;
		if (iterTemp == m_fileList.end()) {
			iterTemp = m_fileList.begin();
		}
		if (iterTemp == m_iterStart) {
			// we are finished with this folder
			if (!m_bWrapAroundFolder && sm_eMode == Helpers::NM_LoopDirectory) {
				return this;
			}
			CFileList* pNextList = WrapToNextImage();
			if (pNextList == NULL) {
				// no next found, go to source of the prev->prev chain
				pNextList = this;
				while (pNextList->m_prev != NULL) pNextList = pNextList->m_prev;
				if (pNextList != this) {
					return m_bWrapAroundFolder ? GotoFirstShown() : this; // stop here, do not wrap around
				}
			}
			if (pNextList != this) {
				// leave current iterator on m_iterStart and return the new list
				return pNextList;
			}
		}
		NextInFolder();
	} else {
		// current filelist is empty, try to go to another folder
		CFileList* pNextList = WrapToNextImage();
		if (pNextList != NULL) {
			return pNextList;
		}
	}
	return this;
}

CFileList* CFileList::Prev() {
	EnsureFileListReady();
	m_nMarkedIndexShow = -1;
	if (m_iter == m_iterStart) {
		if (sm_eMode == Helpers::NM_LoopDirectory) {
			if (!m_bWrapAroundFolder) {
				return this;
			}
			if (m_iter == m_fileList.begin()) {
				MoveIterToLast();
			} else {
				m_iter--;
			}
			return this;
		} else {
			return WrapToPrevImage();
		}
	}
	if (m_fileList.size() > 0) {
		if (m_iter == m_fileList.begin()) {
			m_iter = m_fileList.end();
			m_iter--;
		} else {
			m_iter--;
		}
	}
	return this;
}

void CFileList::First() {
	EnsureFileListReady();
	m_nMarkedIndexShow = -1;
	m_iter = m_iterStart = m_fileList.begin();
}

void CFileList::Last() {
	EnsureFileListReady();
	m_nMarkedIndexShow = -1;
	MoveIterToLast();
	m_iterStart = m_fileList.begin();
}

CFileList* CFileList::AwayFromCurrent() {
	EnsureFileListReady();
	LPCTSTR sCurrentFile = Current();
	LPCTSTR sNextFile = PeekNextPrev(1, true, false);
	if (sCurrentFile == NULL || sNextFile == NULL || _tcscmp(sCurrentFile, sNextFile) == 0) {
		CFileList* pFileList = Prev();
		if (Current() != NULL && sCurrentFile != NULL && _tcscmp(sCurrentFile, Current()) == 0) {
			// not moved away, only one image
			m_iter = m_fileList.end();
		}
		return pFileList;
	} else {
		return Next();
	}
}

LPCTSTR CFileList::Current() const {
	if (m_iter != m_fileList.end()) {
		return m_iter->GetName();
	} else {
		return NULL;
	}
}

LPCTSTR CFileList::CurrentFileTitle() const {
	LPCTSTR sCurrent = Current();
	if (sCurrent != NULL) {
		LPCTSTR sTitle = _tcsrchr(sCurrent, _T('\\'));
		if (sTitle == NULL) sTitle = sCurrent; else sTitle++;
		return sTitle;
	} else {
		return NULL;
	}
}

LPCTSTR CFileList::CurrentDirectory() const {
	if (m_sDirectory.GetLength() > 0) {
		return m_sDirectory;
	} else {
		return NULL;
	}
}

int CFileList::CurrentIndex() const {
	// Do not block: while a background scan is running the index is only based on what is visible
	int i = 0;
	std::list<CFileDesc>::const_iterator iter;
	for (iter = m_fileList.begin( ); iter != m_fileList.end( ); iter++ ) {
		if (iter == m_iter) {
			return i;
		}
		i++;
	}
	return -1;
}

const FILETIME* CFileList::CurrentModificationTime() const {
	if (m_iter != m_fileList.end()) {
		return &(m_iter->GetLastModTime());
	} else {
		return NULL;
	}
}

LPCTSTR CFileList::PeekNextPrev(int nIndex, bool bForward, bool bToggle) {
	EnsureFileListReady();
	if (bToggle) {
		return (m_nMarkedIndexShow == 0) ? m_sMarkedFile : m_sMarkedFileCurrent;
	} else {
		std::list<CFileDesc>::iterator thisIter = m_iter;
		LPCTSTR sFileName;
		if (nIndex != 0) {
			CFileList* pFL = bForward ? Next() : Prev();
			sFileName = pFL->PeekNextPrev(nIndex-1, bForward, bToggle);
		} else {
			sFileName = Current();
		}
		m_iter = thisIter;
		return sFileName;
	}
}

void CFileList::SetSorting(Helpers::ESorting eSorting, bool sortAscending) {
	EnsureFileListReady();
	if (eSorting != CFileDesc::GetSorting() || sortAscending != CFileDesc::IsSortedAscending()) {
		CString sThisFile = (m_iter != m_fileList.end()) ? m_iter->GetName() : "";
		CFileDesc::SetSorting(eSorting, sortAscending);
		m_fileList.sort();
		m_iter = FindFile(sThisFile);
		m_iterStart = m_bWrapAroundFolder ? m_iter : m_fileList.begin();
	}
}

Helpers::ESorting CFileList::GetSorting() const {
	return CFileDesc::GetSorting();
}

bool CFileList::IsSortedAscending() const {
	return CFileDesc::IsSortedAscending();
}

void CFileList::SetNavigationMode(Helpers::ENavigationMode eMode) {
	if (m_bIsSlideShowList) {
		return;
	}

	// Note: intentionally does NOT wait for a background scan - startup sets this
	// right after constructing a seeded list so the first image can load immediately.
	sm_eMode = eMode;
	DeleteHistory();
	m_nLevel = 0;
	m_iterStart = m_bWrapAroundFolder ? m_iter : m_fileList.begin();
}

void CFileList::MarkCurrentFile() {
	LPCTSTR sCurrent = Current();
	if (::GetFileAttributes(sCurrent) != INVALID_FILE_ATTRIBUTES) {
		m_sMarkedFile = CString(sCurrent);
		m_sMarkedFileCurrent = _T("");
		m_nMarkedIndexShow = -1;
	}
}

bool CFileList::FileMarkedForToggle() {
	return !m_sMarkedFile.IsEmpty();
}

void CFileList::ToggleBetweenMarkedAndCurrentFile() {
	EnsureFileListReady();
	if (m_nMarkedIndexShow == -1) {
		m_nMarkedIndexShow = 0;
	}
	LPCTSTR sNewFile = (m_nMarkedIndexShow == 0) ? m_sMarkedFile : m_sMarkedFileCurrent;
	if (sNewFile[0] == 0) {
		return;
	}
	if (m_nMarkedIndexShow == 0) {
		m_sMarkedFileCurrent = Current();
	}

	m_sInitialFile = sNewFile;
	int nPos = m_sInitialFile.ReverseFind(_T('\\'));
	m_sDirectory = (nPos > 0) ? m_sInitialFile.Left(nPos) : _T(""); // the backslash is stripped away!

	DeleteHistory();
	Reload(m_sInitialFile);

	m_nMarkedIndexShow = (m_nMarkedIndexShow + 1) & 1;
}

bool CFileList::CanOpenCurrentFileForReading() const
{
	LPCTSTR sCurrentFile = Current();
	if (sCurrentFile != NULL && sCurrentFile[0] != 0) {
		HANDLE hFile = ::CreateFile(Current(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
		if (hFile != NULL) {
			::CloseHandle(hFile);
			return true;
		}
	}
	return false;
}

void CFileList::DeleteHistory(bool onlyForward) {
	// delete the chain of CFileLists forward and backward and only leave the current node alive
	CFileList* pFileList = this->m_next;
	while (pFileList != NULL && pFileList->m_prev != NULL) {
		CFileList* thisList = pFileList;
		pFileList = pFileList->m_next;
		thisList->m_bDeleteHistory = false; // prevent multiple delete
		delete thisList;
	}
	if (!onlyForward) {
		pFileList = this->m_prev;
		while (pFileList != NULL) {
			CFileList* thisList = pFileList;
			pFileList = pFileList->m_prev;
			thisList->m_bDeleteHistory = false;  // prevent multiple delete
			delete thisList;
		}
		m_prev = NULL;
	}
	m_next = NULL;
	
}

///////////////////////////////////////////////////////////////////////////////////
// Private
///////////////////////////////////////////////////////////////////////////////////

bool CFileList::IsFileListReady() const {
	if (m_hScanThread == NULL) {
		return true;
	}
	return ::WaitForSingleObject(m_hScanDone, 0) == WAIT_OBJECT_0;
}

void CFileList::EnsureFileListReady() {
	if (m_hScanThread != NULL) {
		::WaitForSingleObject(m_hScanThread, INFINITE);
		::CloseHandle(m_hScanThread);
		m_hScanThread = NULL;
	}
	ApplyScanResult();
}

void CFileList::ApplyScanResult() {
	if (m_pScanResult == NULL) {
		return;
	}
	CString sRestore = m_sFileToRestoreAfterScan;
	if (sRestore.IsEmpty() && m_iter != m_fileList.end()) {
		sRestore = m_iter->GetName();
	}
	m_fileList.swap(*m_pScanResult);
	delete m_pScanResult;
	m_pScanResult = NULL;
	m_sFileToRestoreAfterScan.Empty();
	m_iter = FindFile(sRestore);
	m_iterStart = m_bWrapAroundFolder ? m_iter : m_fileList.begin();
}

void CFileList::AbortAsyncScan() {
	if (m_hScanThread != NULL) {
		::SetEvent(m_hScanAbort);
		::WaitForSingleObject(m_hScanThread, INFINITE);
		::CloseHandle(m_hScanThread);
		m_hScanThread = NULL;
	}
	delete m_pScanResult;
	m_pScanResult = NULL;
	if (m_hScanAbort != NULL) {
		::ResetEvent(m_hScanAbort);
	}
}

void CFileList::StartAsyncScan(LPCTSTR sFileToRestore) {
	AbortAsyncScan();
	m_sFileToRestoreAfterScan = (sFileToRestore != NULL) ? sFileToRestore : _T("");
	m_pScanResult = new std::list<CFileDesc>();
	::ResetEvent(m_hScanDone);
	unsigned int nThreadId = 0;
	m_hScanThread = (HANDLE)_beginthreadex(NULL, 0, ScanThreadProc, this, 0, &nThreadId);
	if (m_hScanThread == NULL) {
		// Could not start the thread - fall back to a synchronous scan
		CollectImageFiles(m_sDirectory, *m_pScanResult);
		::SetEvent(m_hScanDone);
		ApplyScanResult();
	}
}

unsigned __stdcall CFileList::ScanThreadProc(void* pThis) {
	CFileList* pList = (CFileList*)pThis;
	std::list<CFileDesc> localList;
	CollectImageFiles(pList->m_sDirectory, localList);
	if (::WaitForSingleObject(pList->m_hScanAbort, 0) != WAIT_OBJECT_0 && pList->m_pScanResult != NULL) {
		pList->m_pScanResult->swap(localList);
	}
	::SetEvent(pList->m_hScanDone);
	return 0;
}

void CFileList::MoveIterToLast() {
	std::list<CFileDesc>::iterator lastIter = m_iter;
	while (m_iter != m_fileList.end()) {
		lastIter = m_iter;
		m_iter++;
	}
	m_iter = lastIter;
}

std::list<CFileDesc>::iterator CFileList::FindFile(const CString& sName) {
	int nStart = sName.ReverseFind(_T('\\')) + 1;
	if (nStart == sName.GetLength()) {
		return m_fileList.begin();
	}
	std::list<CFileDesc>::iterator iter;
	for (iter = m_fileList.begin( ); iter != m_fileList.end( ); iter++ ) {
		if (_tcsicmp((LPCTSTR)sName + nStart, iter->GetTitle()) == 0) {
			return iter;
		}
	}
	return m_fileList.begin(); // in case the file was not found
}

CFileList* CFileList::WrapToNextImage() {
	if (m_next != NULL) {
		assert(sm_eMode != Helpers::NM_LoopDirectory);
		return m_next;
	}

	if (sm_eMode == Helpers::NM_LoopDirectory) {
		return NULL;
	} else if (sm_eMode == Helpers::NM_LoopSameDirectoryLevel) {
		int nPos = m_sDirectory.ReverseFind(_T('\\'));
		if (nPos <= 0) {
			return NULL; // root dir - no siblings
		}
		CString sNextDirRoot = m_sDirectory.Left(nPos);
		CString sThisDirTitle = m_sDirectory.Right(m_sDirectory.GetLength() - nPos - 1);
		// collect all sibling folders
		CFindFile fileFind;
		std::list<CString> dirList;
		if (fileFind.FindFile(sNextDirRoot + "\\*")) {
			if (fileFind.IsDirectory() && !fileFind.IsDots()) {
				dirList.push_back(fileFind.GetFileName());
			}
			while (fileFind.FindNextFile()) {
				if (fileFind.IsDirectory() && !fileFind.IsDots()) {
					dirList.push_back(fileFind.GetFileName());
				}
			}
		}
		if (dirList.size() == 0) {
			return NULL; // no sibling folders
		}
		dirList.sort(); // sort is alphabetically

		// now find the current folder and take the next in list
		// to handle the wrap around, two iterations are needed (in case the current folder is the last in the list)
		std::list<CString>::iterator iter;
		bool bFound = false;
		for (int nStep = 0; nStep < 2; nStep++) {
			for (iter = dirList.begin( ); iter != dirList.end( ); iter++ ) {
				if (iter->CompareNoCase(sThisDirTitle) == 0) {
					bFound = true;
				} else if (bFound) {
					CFileList* pNewList = TryCreateFileList(sNextDirRoot + '\\' + *iter + '\\', 0);
					if (pNewList != NULL) {
						return pNewList;
					}
				}
			}
		}
	} else if (sm_eMode == Helpers::NM_LoopSubDirectories) {
		CFileList* pFileList = FindFileRecursively(m_sDirectory, _T(""), false, m_nLevel, 0);
		return pFileList;
	}
	return NULL;
}

CFileList* CFileList::FindFileRecursively (const CString& sDirectory, const CString& sFindAfter,
										   bool bSearchThisFolder, int nLevel, int nRecursion) {
	if (bSearchThisFolder) {
		CFileList* pFileList = TryCreateFileList(sDirectory + "\\", nLevel);
		if (pFileList != NULL) {
			return pFileList;
		}
	}
	// create a list of all child directories
	CFindFile fileFind;
	std::list<CString> dirList;
	if (fileFind.FindFile(sDirectory + "\\*")) {
		if (fileFind.IsDirectory() && !fileFind.IsDots()) {
			dirList.push_back(fileFind.GetFileName());
		}
		while (fileFind.FindNextFile()) {
			if (fileFind.IsDirectory() && !fileFind.IsDots()) {
				dirList.push_back(fileFind.GetFileName());
			}
		}
	}

	if (dirList.size() > 0) {
		dirList.sort();

		bool bStart = sFindAfter.GetLength() == 0;
		std::list<CString>::iterator iter;
		for (iter = dirList.begin( ); iter != dirList.end( ); iter++ ) {
			if (bStart) {
				CFileList* pFileList = FindFileRecursively(sDirectory + "\\" + *iter, _T(""), true, nLevel+1, nRecursion+1);
				if (pFileList != NULL) {
					return pFileList;
				}
			}
			if (iter->CompareNoCase(sFindAfter) == 0) {
				bStart = true;
			}
		}
	}

	// terminate recursion if on start level
	if (nLevel == 0) {
		return NULL;
	}

	if (nRecursion > 0) {
		return NULL; // this branch is not containing any images
	} else {
		// backtrack
		int nPos = sDirectory.ReverseFind(_T('\\'));
		CString sParentDir = (nPos > 0) ? sDirectory.Left(nPos) : _T("");
		CString sThisDir = sDirectory.Right(sDirectory.GetLength() - nPos - 1);
		return FindFileRecursively(sParentDir, sThisDir, false, nLevel - 1, max(0, nRecursion - 1));
	}
}

CFileList* CFileList::WrapToPrevImage() {
	// This is much easier than going to next image as we never go back to new unknown folders
	if (m_prev != NULL) {
		return m_prev;
	}
	return this;
}

void CFileList::NextInFolder() {
	if (m_fileList.size() > 0) {
		m_iter++;
		if (m_iter == m_fileList.end()) {
			m_iter = m_fileList.begin();
		}
	}
}

CFileList* CFileList::GotoFirstShown() {
	if (sm_eMode == Helpers::NM_LoopDirectory)
		return this;

	LPCTSTR thisFile, prevFile;
	LPCTSTR firstFile = Current();
	CFileList* pThis = this;
	do {
		thisFile = pThis->Current();
		CFileList* pPrev = pThis->Prev();
		pThis = pPrev;
		prevFile = pThis->Current();
	} while (thisFile != NULL && prevFile != NULL && firstFile != NULL && _tcscmp(thisFile, prevFile) != 0 && _tcscmp(prevFile, firstFile) != 0);

	return pThis;
}

CFileList* CFileList::TryCreateFileList(const CString& directory, int nNewLevel) {
	// Check if we already had this directory in the loop, do not create a new loop
	CFileList* pList = this;
	while (pList != NULL) {
		if (pList->m_sDirectory.CompareNoCase(directory.Left(directory.GetLength() - 1)) == 0) {
			return NULL;
		}
		pList = pList->m_prev;
	}

	CFileList* pNewList = new CFileList(directory, m_directoryWatcher, CFileDesc::GetSorting(), CFileDesc::IsSortedAscending(), m_bWrapAroundFolder, nNewLevel);
	pNewList->EnsureFileListReady(); // recursive navigation needs the full list immediately
	if (pNewList->m_fileList.size() > 0) {
		pNewList->m_prev = this;
		m_next = pNewList;
		return pNewList;
	} else {
		delete pNewList;
		return NULL;
	}
}

void CFileList::FindFiles() {
	CollectImageFiles(m_sDirectory, m_fileList);
}

void CFileList::VerifyFiles() {
	std::list<CFileDesc>::iterator iter;
	for (iter = m_fileList.begin( ); iter != m_fileList.end( ); iter++ ) {
		if (::GetFileAttributes(iter->GetName()) == INVALID_FILE_ATTRIBUTES) {
			iter = m_fileList.erase(iter);
			if (iter == m_fileList.end()) {
				break;
			}
		}
	}
}

bool CFileList::IsImageFile(const CString & sEnding) {
	CString sEndingLC = sEnding;
	sEndingLC.MakeLower();
	return IsSupportedEnding(sEndingLC);
}

bool CFileList::TryReadingSlideShowList(const CString & sSlideShowFile) {
	FILE *fptr;
	if ((fptr = _tfopen(sSlideShowFile,_T("rb"))) == NULL) {
		return false;
	}
	// Try to detect if this is a UTF16 Unicode text file or a ANSI or UTF-8 coded file
	const int NUMPROBE = 64;
	uint8 buff[NUMPROBE];
	bool bUnicode;
	bool bUTF8Marker = false;
	int nSeekPos = 0;
	int nRealProbe = (int)fread(buff, 1, NUMPROBE, fptr);
	if (nRealProbe < 16) {
		// file is too short for a good guess
		bUnicode = false;
	} else {
		if (buff[0] == 0xFF && buff[1] == 0xFE) {
			// Unicode byte order marker, only supporting little endian unicode files
			bUnicode = true;
			nSeekPos = 2;
		} else if (buff[0] == 0xEF && buff[1] == 0xBB && buff[2] == 0xBF) {
			// UTF-8 encoded text file
			bUTF8Marker = true;
		} else {
			// Use a heuristic in case the BOM is missing
			int nGood = 0;
			for (int i = 0; i < nRealProbe; i++) {
				if (i & 1) {
					if (buff[i] == 0) nGood++;
				} else {
					if (buff[i] != 0) nGood++;
				}
			}
			bUnicode = nGood > nRealProbe*2/3;
		}
	}

	bool bIsUTF8EncodedXML = strstr((char*)buff, "encoding=\"utf-8\"") != NULL;
	if (bUTF8Marker || bIsUTF8EncodedXML) {
		// UTF-8 encoded text file, open the file in UTF-8 mode, it will be read as Unicode
		fclose(fptr);
		if ((fptr = _tfopen(sSlideShowFile,_T("r, ccs=UTF-8"))) == NULL) {
			return false;
		}
		nSeekPos = bIsUTF8EncodedXML ? max(0, (int)(strchr((char*)buff, '<') - (char*)buff)) : 3;
		bUnicode = true;
	}

	int FILE_BUFFER_SIZE = CSettingsProvider::This().MaxSlideShowFileListSize() * 1024;
	char* fileBuff = new char[FILE_BUFFER_SIZE];
	char* fileBuffOrig = fileBuff;
	wchar_t* wideFileBuff = (wchar_t*)fileBuff; // same buffer interpreted as Unicode
	fseek(fptr, nSeekPos, SEEK_SET);
	int nRealFileSizeChars = (int)fread(fileBuff, 1, FILE_BUFFER_SIZE, fptr);
	if (bUnicode) nRealFileSizeChars = nRealFileSizeChars/2;

	const int LINE_BUFF_SIZE = 512;
	TCHAR lineBuff[LINE_BUFF_SIZE + 1];
	bool bValid = true;
	int nTotalChars = 0;

	do {
		int nNumChars = 0;
		if (bUnicode) {
			wchar_t* pRunning = wideFileBuff;
			bool bIsNull = false;
			while (*pRunning != L'\n' && nNumChars < LINE_BUFF_SIZE && nTotalChars < nRealFileSizeChars) {
				if (*pRunning == 0) {
					bIsNull = true;
				}
				pRunning++; nNumChars++; nTotalChars++;
			}
			bValid = nNumChars < 512 && !bIsNull;
			if (bValid) {
				memcpy(lineBuff, wideFileBuff, (pRunning - wideFileBuff)*sizeof(TCHAR));
			}
			wideFileBuff = pRunning+1;
			nTotalChars++;
		} else {
			char* pRunning = fileBuff;
			bool bIsNull = false;
			while (*pRunning != '\n' && nNumChars < LINE_BUFF_SIZE && nTotalChars < nRealFileSizeChars) {
				if (*pRunning == 0) {
					bIsNull = true;
				}
				pRunning++; nNumChars++; nTotalChars++;
			}
			bValid = nNumChars < LINE_BUFF_SIZE && !bIsNull;
			if (bValid) {
				size_t nDummy;
				mbstowcs_s(&nDummy, lineBuff, LINE_BUFF_SIZE, fileBuff, pRunning - fileBuff);
			}
			fileBuff = pRunning+1;
			nTotalChars++;
		}
		if (!bValid) {
			// the file contains very long lines or null characters, it is most likely not a text file
			fclose(fptr);
			delete[] fileBuffOrig;
			return false;
		}
		// one line in lineBuff, check if there is a valid file name
		bool bRelativePath = false;
		lineBuff[nNumChars] = _T('\n'); // force end
		lineBuff[nNumChars + 1] = 0; // terminate line string
		TCHAR* pStart = _tcsstr(lineBuff, _T("\\\\"));
		if (pStart == NULL) {
			pStart = _tcsstr(lineBuff+1, _T(":\\"));
			if (pStart != NULL) {
				pStart--;
			} else {
				// try to find file name with relative path
				LPCTSTR* allFileEndings = GetSupportedFileEndingList();
				for (int i = 0; i < nNumEndings; i++) {
					pStart = Helpers::stristr(lineBuff, (LPCTSTR)(CString(_T(".")) + allFileEndings[i]));
					if (pStart != NULL) {
						while (pStart >= lineBuff && *pStart != _T('"') && *pStart != _T('>')) pStart--;
						pStart++;
						bRelativePath = true;
						break;
					}
				}
			}
			
		}
		if (pStart != NULL) {
			// extract file name and add to list of files to show
			TCHAR* pEnd = pStart;
			while (*pEnd != _T('\r') && *pEnd != _T('\n') && *pEnd != _T('"') && *pEnd != _T('<')) {
				pEnd++;
			}
			*pEnd = 0;
			CFindFile fileFind;
			CString sPath = bRelativePath ? (m_sDirectory + _T('\\') + pStart) : pStart;
			if (fileFind.FindFile(sPath)) {
				AddToFileList(m_fileList, fileFind, NULL);
			}
		}
	} while (nTotalChars < nRealFileSizeChars);

	fclose(fptr);
	delete[] fileBuffOrig;
	return true;
}
