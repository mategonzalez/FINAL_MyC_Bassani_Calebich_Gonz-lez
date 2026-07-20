/* user_diskio.c
 * Driver de bajo nivel SD-over-SPI para FatFs (STM32 HAL)
 * Reemplaza el contenido generado por CubeMX en las funciones
 * SD_disk_status / SD_disk_initialize / SD_disk_read / SD_disk_write / SD_disk_ioctl
 *
 * AJUSTAR: nombre del handle SPI (hspi1) y pin/puerto de CS según tu proyecto.
 */

#include "diskio.h"
#include <string.h>
#include "ff_gen_drv.h"
#include "main.h"  // define extern pines
extern SPI_HandleTypeDef hspi1;


/* ---------- AJUSTAR ESTO A TU HARDWARE ---------- */
#define SD_SPI_HANDLE      hspi1
#define SD_CS_GPIO_Port    CS_GPIO_Port   // reemplazar por el label real de CubeMX
#define SD_CS_Pin          CS_Pin
/* ------------------------------------------------- */

#define SD_CS_LOW()   HAL_GPIO_WritePin(CS_GPIO_Port, CS_Pin, GPIO_PIN_RESET)
#define SD_CS_HIGH()  HAL_GPIO_WritePin(CS_GPIO_Port, CS_Pin, GPIO_PIN_SET)

/* Comandos SD */
#define CMD0   0    // GO_IDLE_STATE
#define CMD8   8    // SEND_IF_COND
#define CMD9   9    // SEND_CSD
#define CMD12  12   // STOP_TRANSMISSION
#define CMD16  16   // SET_BLOCKLEN
#define CMD17  17   // READ_SINGLE_BLOCK
#define CMD18  18   // READ_MULTIPLE_BLOCK
#define CMD24  24   // WRITE_BLOCK
#define CMD25  25   // WRITE_MULTIPLE_BLOCK
#define CMD41  41   // SD_SEND_OP_COND (ACMD)
#define CMD55  55   // APP_CMD
#define CMD58  58   // READ_OCR

/* Tipos de tarjeta */
#define CT_MMC   0x01
#define CT_SD1   0x02
#define CT_SD2   0x04
#define CT_SDC   (CT_SD1 | CT_SD2)
#define CT_BLOCK 0x08

static volatile DSTATUS Stat = STA_NOINIT;
static uint8_t CardType = 0;

/* ---------- SPI helpers ---------- */
static uint8_t SPI_TxRx(uint8_t d)
{
    uint8_t r;
    HAL_SPI_TransmitReceive(&SD_SPI_HANDLE, &d, &r, 1, 100);
    return r;
}

static void SPI_RxBuf(uint8_t *buf, uint16_t len)
{
    uint8_t tx = 0xFF;
    for (uint16_t i = 0; i < len; i++)
        HAL_SPI_TransmitReceive(&SD_SPI_HANDLE, &tx, &buf[i], 1, 100);
}

static void SPI_TxBuf(const uint8_t *buf, uint16_t len)
{
    uint8_t rx;
    for (uint16_t i = 0; i < len; i++)
        HAL_SPI_TransmitReceive(&SD_SPI_HANDLE, (uint8_t*)&buf[i], &rx, 1, 100);
}

static uint8_t SD_WaitReady(uint32_t timeout_ms)
{
    uint8_t res;
    uint32_t t0 = HAL_GetTick();
    do { res = SPI_TxRx(0xFF); } while (res != 0xFF && (HAL_GetTick() - t0) < timeout_ms);
    return res;
}

static void SD_Deselect(void)
{
    SD_CS_HIGH();
    SPI_TxRx(0xFF);
}

static uint8_t SD_Select(void)
{
    SD_CS_LOW();
    SPI_TxRx(0xFF);
    if (SD_WaitReady(500) == 0xFF) return 1;
    SD_Deselect();
    return 0;
}

/* Recibe un bloque de datos (token 0xFE + payload + 2 bytes CRC descartados) */
static uint8_t SD_RxDataBlock(uint8_t *buf, uint16_t len)
{
    uint8_t token;
    uint32_t t0 = HAL_GetTick();
    do { token = SPI_TxRx(0xFF); } while (token == 0xFF && (HAL_GetTick() - t0) < 200);
    if (token != 0xFE) return 0;

    SPI_RxBuf(buf, len);
    SPI_TxRx(0xFF); SPI_TxRx(0xFF); // CRC dummy
    return 1;
}

/* Envia un bloque de datos con token dado */
static uint8_t SD_TxDataBlock(const uint8_t *buf, uint8_t token)
{
    uint8_t resp;

    if (SD_WaitReady(500) != 0xFF) return 0;

    SPI_TxRx(token);
    if (token != 0xFD) { // no es "stop tran"
        SPI_TxBuf(buf, 512);
        SPI_TxRx(0xFF); SPI_TxRx(0xFF); // CRC dummy

        resp = SPI_TxRx(0xFF);
        if ((resp & 0x1F) != 0x05) return 0; // data rejected
    }
    return 1;
}

static uint8_t SD_SendCmd(uint8_t cmd, uint32_t arg)
{
    uint8_t n, res;

    if (cmd & 0x80) { // ACMD
        cmd &= 0x7F;
        res = SD_SendCmd(CMD55, 0);
        if (res > 1) return res;
    }

    SD_Deselect();
    if (!SD_Select()) return 0xFF;

    uint8_t crc = 0x01;
    if (cmd == CMD0) crc = 0x95;
    if (cmd == CMD8) crc = 0x87;

    uint8_t buf[6] = {
        (uint8_t)(0x40 | cmd),
        (uint8_t)(arg >> 24), (uint8_t)(arg >> 16),
        (uint8_t)(arg >> 8),  (uint8_t)arg,
        crc
    };
    for (int i = 0; i < 6; i++) SPI_TxRx(buf[i]);

    if (cmd == CMD12) SPI_TxRx(0xFF);

    n = 10;
    do { res = SPI_TxRx(0xFF); } while ((res & 0x80) && --n);

    return res;
}

/* ---------- API que usa FatFs ---------- */

DSTATUS SD_disk_status(BYTE pdrv)
{
    if (pdrv) return STA_NOINIT;
    return Stat;
}

DSTATUS SD_disk_initialize(BYTE pdrv)
{
    uint8_t n, ty = 0, ocr[4];
    uint32_t tmr;

    if (pdrv) return STA_NOINIT;

    SD_CS_HIGH();
    for (n = 0; n < 10; n++) SPI_TxRx(0xFF); // >=74 clocks con CS en alto

    if (SD_SendCmd(CMD0, 0) == 1) { // idle state
        if (SD_SendCmd(CMD8, 0x1AA) == 1) { // SDv2?
            for (n = 0; n < 4; n++) ocr[n] = SPI_TxRx(0xFF);
            if (ocr[2] == 0x01 && ocr[3] == 0xAA) {
                for (tmr = 1000; tmr; tmr--) {
                    if (SD_SendCmd(0x80 | CMD41, 1UL << 30) == 0) break;
                    HAL_Delay(1);
                }
                if (tmr && SD_SendCmd(CMD58, 0) == 0) {
                    for (n = 0; n < 4; n++) ocr[n] = SPI_TxRx(0xFF);
                    ty = (ocr[0] & 0x40) ? (CT_SD2 | CT_BLOCK) : CT_SD2;
                }
            }
        } else { // SDv1 (sin soporte MMC para simplificar)
            if (SD_SendCmd(0x80 | CMD41, 0) <= 1) {
                ty = CT_SD1;
                for (tmr = 1000; tmr; tmr--) {
                    if (SD_SendCmd(0x80 | CMD41, 0) == 0) break;
                    HAL_Delay(1);
                }
                if (!tmr || SD_SendCmd(CMD16, 512) != 0) ty = 0;
            }
        }
    }
    CardType = ty;
    SD_Deselect();

    if (ty) {
        Stat &= ~STA_NOINIT;
    } else {
        Stat = STA_NOINIT;
    }
    return Stat;
}

DRESULT SD_disk_read(BYTE pdrv, BYTE *buff, DWORD sector, UINT count)
{
    if (pdrv || !count) return RES_PARERR;
    if (Stat & STA_NOINIT) return RES_NOTRDY;

    if (!(CardType & CT_BLOCK)) sector *= 512; // direccion en bytes si no es SDHC/SDXC

    if (count == 1) {
        if (SD_SendCmd(CMD17, sector) == 0) {
            if (SD_RxDataBlock(buff, 512)) count = 0;
        }
    } else {
        if (SD_SendCmd(CMD18, sector) == 0) {
            do {
                if (!SD_RxDataBlock(buff, 512)) break;
                buff += 512;
            } while (--count);
            SD_SendCmd(CMD12, 0);
        }
    }
    SD_Deselect();
    return count ? RES_ERROR : RES_OK;
}

DRESULT SD_disk_write(BYTE pdrv, const BYTE *buff, DWORD sector, UINT count)
{
    if (pdrv || !count) return RES_PARERR;
    if (Stat & STA_NOINIT) return RES_NOTRDY;

    if (!(CardType & CT_BLOCK)) sector *= 512;

    if (count == 1) {
        if (SD_SendCmd(CMD24, sector) == 0) {
            if (SD_TxDataBlock(buff, 0xFE)) count = 0;
        }
    } else {
        if (CardType & CT_SDC) SD_SendCmd(0x80 | 23, count); // ACMD23: pre-erase
        if (SD_SendCmd(CMD25, sector) == 0) {
            do {
                if (!SD_TxDataBlock(buff, 0xFC)) break;
                buff += 512;
            } while (--count);
            if (!SD_TxDataBlock(0, 0xFD)) count = 1; // stop token
        }
    }
    SD_Deselect();
    return count ? RES_ERROR : RES_OK;
}

DRESULT SD_disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    DRESULT res = RES_OK;

    if (pdrv) return RES_PARERR;
    if (Stat & STA_NOINIT) return RES_NOTRDY;

    switch (cmd) {
        case CTRL_SYNC:
            if (SD_Select()) SD_Deselect();
            break;

        case GET_SECTOR_COUNT: {
            uint8_t csd[16];
            if (SD_SendCmd(CMD9, 0) == 0 && SD_RxDataBlock(csd, 16)) {
                if ((csd[0] >> 6) == 1) { // CSD v2 (SDHC/SDXC)
                    DWORD csize = ((DWORD)(csd[7] & 0x3F) << 16) | ((DWORD)csd[8] << 8) | csd[9];
                    *(DWORD*)buff = (csize + 1) << 10;
                } else { // CSD v1
                    DWORD csize = ((DWORD)(csd[6] & 0x03) << 10) | ((DWORD)csd[7] << 2) | (csd[8] >> 6);
                    uint8_t n = ((csd[9] & 0x03) << 1) | (csd[10] >> 7);
                    *(DWORD*)buff = (csize + 1) << (n + 2 - 9);
                }
            } else {
                res = RES_ERROR;
            }
            SD_Deselect();
            break;
        }

        case GET_SECTOR_SIZE:
            *(WORD*)buff = 512;
            break;

        case GET_BLOCK_SIZE:
            *(DWORD*)buff = 1;
            break;

        default:
            res = RES_PARERR;
    }
    return res;
}

const Diskio_drvTypeDef USER_Driver =
{
  SD_disk_initialize,
  SD_disk_status,
  SD_disk_read,
#if _USE_WRITE == 1
  SD_disk_write,
#endif
#if _USE_IOCTL == 1
  SD_disk_ioctl,
#endif
};
