/* ============================================================================
 *
 * DTC-1200 & STC-1200 Digital Transport Controllers for
 * Ampex MM-1200 Tape Machines
 *
 * Copyright (C) 2016-2024, RTZ Professional Audio, LLC
 * All Rights Reserved
 *
 * RTZ is registered trademark of RTZ Professional Audio, LLC
 *
 * ============================================================================
 *
 * Copyright (c) 2014, Texas Instruments Incorporated
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * *  Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *
 * *  Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * *  Neither the name of Texas Instruments Incorporated nor the names of
 *    its contributors may be used to endorse or promote products derived
 *    from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS;
 * OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR
 * OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE,
 * EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/* XDCtools Header files */
#include <xdc/std.h>
#include <xdc/cfg/global.h>
#include <xdc/runtime/Assert.h>
#include <xdc/runtime/Diags.h>
#include <xdc/runtime/System.h>
#include <xdc/runtime/Error.h>
#include <xdc/runtime/Memory.h>

/* BIOS Header files */
#include <ti/sysbios/BIOS.h>
#include <ti/sysbios/knl/Semaphore.h>
#include <ti/sysbios/knl/Event.h>
#include <ti/sysbios/knl/Mailbox.h>
#include <ti/sysbios/knl/Task.h>
#include <ti/sysbios/knl/Clock.h>
#include <ti/sysbios/knl/Queue.h>
#include <ti/sysbios/knl/Swi.h>
#include <ti/sysbios/gates/GateMutex.h>
#include <ti/sysbios/family/arm/m3/Hwi.h>

/* TI-RTOS Driver files */
#include <ti/drivers/GPIO.h>
#include <ti/drivers/SPI.h>
#include <ti/drivers/SDSPI.h>
#include <ti/drivers/UART.h>

/* Standard C library header files */
#include <file.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <stdbool.h>
#include <stdlib.h>

/* STC1200 Board Header file */
#include "STC1200.h"
#include "Board.h"

/* Default AT45DB parameters structure */
const SMPTE_Params SMPTE_defaultParams = {
    0,
    NULL,
    NULL,
    NULL
};

/* Static Function Prototypes */
static Void gpioSMPTEHwi(unsigned int index);
static Void SMPTEReadTask(UArg arg0, UArg arg1);
static bool SMPTE_Transaction(SMPTE_Handle handle, uint16_t cmd, uint16_t* reply);

//*****************************************************************************
// SMPTE Controller Construction/Destruction
//*****************************************************************************

SMPTE_Handle SMPTE_construct(SMPTE_Object *obj, SMPTE_Params *params)
{
    /* Initialize the object's fields */
    obj->gpioCS     = params->gpioCS;
    obj->spiHandle  = params->spiHandle;
    obj->i2cHandle  = params->i2cHandle;
    obj->gateHandle = params->gateHandle;

    return (SMPTE_Handle)obj;
}

SMPTE_Handle SMPTE_create(SMPTE_Params *params)
{
    SMPTE_Handle handle;
    Error_Block eb;

    Error_init(&eb);

    handle = Memory_alloc(NULL, sizeof(SMPTE_Object), NULL, &eb);

    if (handle == NULL)
        return NULL;

    handle = SMPTE_construct(handle, params);

    return handle;
}

Void SMPTE_delete(SMPTE_Handle handle)
{
    SMPTE_destruct(handle);

    Memory_free(NULL, handle, sizeof(SMPTE_Object));
}

Void SMPTE_destruct(SMPTE_Handle handle)
{
    Assert_isTrue((handle != NULL), NULL);
}

Void SMPTE_Params_init(SMPTE_Params *params)
{
    Assert_isTrue(params != NULL, NULL);

    *params = SMPTE_defaultParams;
}

//*****************************************************************************
// Initialize reader task to read SPI0 from SMPTE daugher on the STC
// expansion connector.
//*****************************************************************************

bool SMPTE_startup(SMPTE_Handle handle)
{
    Task_Params taskParams;
    Error_Block eb;

    /* Create interrupt read task */
    Error_init(&eb);

    Task_Params_init(&taskParams);

    taskParams.stackSize = 1024;
    taskParams.priority  = 10;
    taskParams.arg0      = (UArg)handle;

    Task_create((Task_FuncPtr)SMPTEReadTask, &taskParams, &eb);

    /* Setup the GPIO pin interrupt handler and enable it */
    GPIO_setCallback(Board_SMPTE_INT_N, gpioSMPTEHwi);
    //GPIO_enableInt(Board_SMPTE_INT_N);

	return true;
}

/* interrupts not used currently, but this is the hanler function */
Void gpioSMPTEHwi(unsigned int index)
{

}

/* This task is the main SMPTE slave reader. It sits blocked waiting to read any
 * time code data clocked in over SPI from the SMPTE daughter card. When a read
 * completes, the data is passed on for further processing.
 */

Void SMPTEReadTask(UArg arg0, UArg arg1)
{
    uint16_t txbuf[4];
    uint16_t rxbuf[4];
    SPI_Transaction transaction;
    uint32_t key;

    SMPTE_Handle smpteHandle = (SMPTE_Handle)arg0;

    while (TRUE)
    {
        memset(txbuf, 0, sizeof(txbuf));
        memset(rxbuf, 0, sizeof(txbuf));

        /*** Read the data ***/
        transaction.count = 3;
        transaction.txBuf = (Ptr)&txbuf[0];
        transaction.rxBuf = (Ptr)&rxbuf[0];

        /* Send the SPI transaction */
        SPI_transfer(smpteHandle->spiHandle, &transaction);

        /* Pull out time members into global data buffer */
        key = Hwi_disable();
        g_sys.smpteTime.flags = (uint8_t)((rxbuf[0]) & 0xFF);
        g_sys.smpteTime.frame = (uint8_t)((rxbuf[1]) & 0xFF);
        g_sys.smpteTime.secs  = (uint8_t)((rxbuf[1] >> 8) & 0xFF);
        g_sys.smpteTime.mins  = (uint8_t)((rxbuf[2]) & 0xFF);
        g_sys.smpteTime.hour  = (uint8_t)((rxbuf[2] >> 8) & 0xFF);
        g_sys.smpteTime.tens  = 0;
        Hwi_restore(key);

        /* Signal the TCP worker thread that position has changed */
        Event_post(g_eventTransport, Event_Id_00);
    }
}

//*****************************************************************************
// Read/Write a command to the SMPTE slave board
//*****************************************************************************

static bool SMPTE_Transaction(SMPTE_Handle handle, uint16_t cmd, uint16_t* reply)
{
    bool success;
    I2C_Transaction i2cTransaction;

    /* Serialize access to SMPTE controller */
    IArg key = GateMutex_enter(handle->gateHandle);

    uint16_t txWord = cmd;
    uint16_t rxWord = 0;

    i2cTransaction.slaveAddress = SMPTE_I2C_ADDR;

    i2cTransaction.writeCount = 2;
    i2cTransaction.writeBuf   = &txWord;
    i2cTransaction.readCount  = 0;
    i2cTransaction.readBuf    = &rxWord;

    /* Send the command request */
    success = I2C_transfer(handle->i2cHandle, &i2cTransaction);

    Task_sleep(20);

    i2cTransaction.slaveAddress = SMPTE_I2C_ADDR;

    i2cTransaction.writeCount = 0;
    i2cTransaction.writeBuf   = &txWord;
    i2cTransaction.readCount  = 2;
    i2cTransaction.readBuf    = &rxWord;

    /* Read the reply */
    success = I2C_transfer(handle->i2cHandle, &i2cTransaction);

    if (reply)
    {
        *reply = rxWord;
    }

    /* Leave safe access to SMPTE controller */
    GateMutex_leave(handle->gateHandle, key);

    return success;
}

//*****************************************************************************
// SMPTE Controller Commands
//*****************************************************************************

/* Test for presence of SMPTE controller daughter card */

bool SMPTE_probe(SMPTE_Handle handle)
{
    uint16_t cmd;
    uint16_t revid = 0;

    cmd = SMPTE_REG_SET(SMPTE_REG_REVID) | SMPTE_DATA_SET(0xBC);

    if (!SMPTE_Transaction(handle, cmd, &revid))
        return false;

    return (revid == SMPTE_CARD_REVID) ? true : false;
}

/* Get SMPTE module firmware version */

bool SMPTE_get_revid(SMPTE_Handle handle, uint16_t *revid)
{
    uint16_t cmd;
    uint16_t reply = 0;

    cmd = SMPTE_REG_SET(SMPTE_REG_REVID);

    if (!SMPTE_Transaction(handle, cmd, &reply))
        return false;

    *revid = reply;

    return true;
}

//*****************************************************************************
// SMPTE Encoder Commands
//*****************************************************************************

bool SMPTE_encoder_start(SMPTE_Handle handle, bool reset)
{
    uint16_t cmd;
    uint16_t reply = 0;

    cmd = SMPTE_REG_SET(SMPTE_REG_ENCCTL) |
          SMPTE_ENCCTL_FPS(g_sys.cfgSTC.smpteFPS) |
          SMPTE_ENCCTL_ENABLE;

    /* Reset start time to zero if reset flag specified,
     * otherwise resume counting at the last stop time.
     */
    if (reset)
        cmd |=  SMPTE_ENCCTL_RESET;

    g_sys.smpteMode = STC_SMPTE_ENCODER;

    if (!SMPTE_Transaction(handle, cmd, &reply))
        return false;

    return true;
}

bool SMPTE_encoder_stop(SMPTE_Handle handle)
{
    uint16_t cmd;
    uint16_t reply = 0;

    cmd = SMPTE_REG_SET(SMPTE_REG_ENCCTL) |
          SMPTE_ENCCTL_DISABLE;

    g_sys.smpteMode = STC_SMPTE_OFF;

    if (!SMPTE_Transaction(handle, cmd, &reply))
        return false;

    return true;
}

/* Set the encoder starting time in HH:MM:SS:Frame.
 * The encoder must not be running when calling this.
 */
bool SMPTE_encoder_set_time(SMPTE_Handle handle,
                            uint8_t hours, uint8_t mins,
                            uint8_t secs, uint8_t frame)
{
    uint16_t cmd;
    uint16_t reply = 0;

    /* Encoder must be stopped before changing the time */
    SMPTE_encoder_stop(handle);

    /* Set the hours register */
    cmd = SMPTE_REG_SET(SMPTE_REG_HOUR) | SMPTE_DATA_SET(hours);

    if (!SMPTE_Transaction(handle, cmd, &reply))
        return false;

    /* Set the minutes register */
    cmd = SMPTE_REG_SET(SMPTE_REG_MINS) | SMPTE_DATA_SET(mins);

    if (!SMPTE_Transaction(handle, cmd, &reply))
        return false;

    /* Set the seconds register */
    cmd = SMPTE_REG_SET(SMPTE_REG_SECS) | SMPTE_DATA_SET(secs);

    if (!SMPTE_Transaction(handle, cmd, &reply))
        return false;

    /* Set the frame register */
    cmd = SMPTE_REG_SET(SMPTE_REG_FRAME) | SMPTE_DATA_SET(frame);

    if (!SMPTE_Transaction(handle, cmd, &reply))
        return false;

    return true;
}

//*****************************************************************************
// SMPTE Decoder Commands
//*****************************************************************************

bool SMPTE_decoder_start(SMPTE_Handle handle)
{
    uint16_t cmd;
    uint16_t reply = 0;

    cmd = SMPTE_REG_SET(SMPTE_REG_DECCTL) |
          SMPTE_DECCTL_FPS(g_sys.cfgSTC.smpteFPS) |
          SMPTE_DECCTL_ENABLE;

    if (!SMPTE_Transaction(handle, cmd, &reply))
        return false;

    return true;
}

bool SMPTE_decoder_stop(SMPTE_Handle handle)
{
    uint16_t cmd;
    uint16_t reply = 0;

    cmd = SMPTE_REG_SET(SMPTE_REG_DECCTL) |
          SMPTE_DECCTL_DISABLE;

    if (!SMPTE_Transaction(handle, cmd, &reply))
        return false;

    return true;
}

/* End-Of-File */
