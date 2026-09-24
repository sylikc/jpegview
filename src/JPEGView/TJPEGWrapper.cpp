
#include "stdafx.h"
#include "TJPEGWrapper.h"
#include "libjpeg-turbo\include\turbojpeg.h"
#include "MaxImageDef.h"

// Standard IJG luminance quantization table (quality 50)
static const int c_stdLumQuant[64] = {
	16, 11, 10, 16, 24, 40, 51, 61,
	12, 12, 14, 19, 26, 58, 60, 55,
	14, 13, 16, 24, 40, 57, 69, 56,
	14, 17, 22, 29, 51, 87, 80, 62,
	18, 22, 37, 56, 68, 109, 103, 77,
	24, 35, 55, 64, 81, 104, 113, 92,
	49, 64, 78, 87, 103, 121, 120, 101,
	72, 92, 95, 98, 112, 100, 103, 99
};

// Reverse of IJG jpeg_quality_scaling: derive quality 1..100 from a quant table.
// Uses mean absolute deviation against the standard table scaled for each candidate quality.
static int QualityFromQuantTable(const int quant[64]) {
	int bestQuality = -1;
	double bestError = 1e30;
	for (int q = 1; q <= 100; q++) {
		int scale = (q < 50) ? (5000 / q) : (200 - 2 * q);
		double error = 0.0;
		for (int i = 0; i < 64; i++) {
			int expected = (c_stdLumQuant[i] * scale + 50) / 100;
			if (expected < 1) expected = 1;
			if (expected > 255) expected = 255;
			double diff = (double)(quant[i] - expected);
			error += diff * diff;
		}
		if (error < bestError) {
			bestError = error;
			bestQuality = q;
		}
	}
	return bestQuality;
}

void * TurboJpeg::ReadImage(int &width,
					   int &height,
					   int &nchannels,
					   TJSAMP &chromoSubsampling,
					   bool &outOfMemory,
					   const void *buffer,
					   int sizebytes)
{
	outOfMemory = false;
	width = height = 0;
	nchannels = 3;
	chromoSubsampling = TJSAMP_420;

	tjhandle hDecoder = tj3Init(TJINIT_DECOMPRESS);
	if (hDecoder == NULL) {
		return NULL;
	}

	unsigned char* pPixelData = NULL;
	int nResult = tj3DecompressHeader(hDecoder, (unsigned char*)buffer, sizebytes);
	if (nResult == 0) {
		width = tj3Get(hDecoder, TJPARAM_JPEGWIDTH);
		height = tj3Get(hDecoder, TJPARAM_JPEGHEIGHT);
		chromoSubsampling = (TJSAMP)tj3Get(hDecoder, TJPARAM_SUBSAMP);
		if (abs((double)width * height) > MAX_IMAGE_PIXELS) {
			outOfMemory = true;
		} else if (width <= MAX_IMAGE_DIMENSION && height <= MAX_IMAGE_DIMENSION && chromoSubsampling != TJSAMP_UNKNOWN) {
			pPixelData = new(std::nothrow) unsigned char[TJPAD(width * 3) * height];
			if (pPixelData != NULL) {
				nResult = tj3Decompress8(hDecoder, (unsigned char*)buffer, sizebytes, pPixelData, TJPAD(width * 3), TJPF_BGR);
				if (nResult != 0) {
					delete[] pPixelData;
					pPixelData = NULL;
				}
			} else {
				outOfMemory = true;
			}
		}
	}

	tj3Destroy(hDecoder);

	return pPixelData;
}

int TurboJpeg::EstimateQuality(const void *buffer, int sizebytes) {
	const unsigned char* pStream = (const unsigned char*)buffer;
	if (pStream == NULL || sizebytes < 4 || pStream[0] != 0xFF || pStream[1] != 0xD8) {
		return -1;
	}

	int nIndex = 2;
	while (nIndex + 3 < sizebytes) {
		if (pStream[nIndex] != 0xFF) {
			break; // entropy-coded data reached, no DQT found first
		}
		unsigned char marker = pStream[nIndex + 1];
		if (marker == 0xFF) { // fill byte
			nIndex++;
			continue;
		}
		if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
			nIndex += 2;
			continue;
		}
		if (marker == 0xDA || marker == 0xD9) {
			break; // SOS / EOI
		}
		int nSegLen = (pStream[nIndex + 2] << 8) | pStream[nIndex + 3];
		if (nSegLen < 2 || nIndex + 2 + nSegLen > sizebytes) {
			break;
		}
		if (marker == 0xDB) { // DQT
			// Only use the first (luminance) table, 8-bit precision
			int nPos = nIndex + 4;
			int nEnd = nIndex + 2 + nSegLen;
			if (nPos < nEnd) {
				int nPqTq = pStream[nPos++];
				int nPrecision = nPqTq >> 4;
				int nTableId = nPqTq & 0x0F;
				if (nTableId == 0 && nPrecision == 0 && nPos + 64 <= nEnd) {
					int quant[64];
					for (int i = 0; i < 64; i++) {
						quant[i] = pStream[nPos + i];
					}
					return QualityFromQuantTable(quant);
				}
			}
		}
		nIndex += 2 + nSegLen;
	}
	return -1;
}

void * TurboJpeg::Compress(const void *source,
					  int width,
					  int height,
					  int &len,
					  bool &outOfMemory,
					  int quality,
					  TJSAMP chromoSamp)
{
	outOfMemory = false;
	len = 0;
	if (quality < 1) quality = 1;
	if (quality > 100) quality = 100;
	// Only standard lossy subsampling modes make sense for 24 bpp BGR input
	if (chromoSamp != TJSAMP_444 && chromoSamp != TJSAMP_422 &&
		chromoSamp != TJSAMP_420 && chromoSamp != TJSAMP_440) {
		chromoSamp = TJSAMP_420;
	}
	tjhandle hEncoder = tj3Init(TJINIT_COMPRESS);
	if (hEncoder == NULL) {
		return NULL;
	}

	unsigned char* pJPEGCompressed = NULL;
	size_t nCompressedLen = 0;
	tj3Set(hEncoder, TJPARAM_SUBSAMP, chromoSamp);
	tj3Set(hEncoder, TJPARAM_QUALITY, quality);
	int nResult = tj3Compress8(hEncoder, (unsigned char*)source, width, TJPAD(width * 3), height, TJPF_BGR,
		&pJPEGCompressed, &nCompressedLen);
	if (nResult != 0 || nCompressedLen > INT_MAX) {
		if (pJPEGCompressed == NULL) {
			outOfMemory = true;
		}
		Free(pJPEGCompressed);
		pJPEGCompressed = NULL;
	}

	len = nCompressedLen;

	tj3Destroy(hEncoder);

	return pJPEGCompressed;
}

void TurboJpeg::Free(void* buffer) {
	tj3Free(buffer);
}
