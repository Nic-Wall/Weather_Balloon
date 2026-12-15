// NOTE: This is a writeup of the aht10.c driver from linux/drivers/hwmon/aht10.c on commit b5c5b67e02406fb48acf57cf2c30a570230fd6aa.
// This writeup was done to learn the formatting and variable naming syntax expected in the kernel.
// It's included here to show I understand what is going on and to rationalize why I'm re-writing a driver that already exists.
// Those rationalizes are three-fold...
// 1. To prove I can perform bitwise arithmetic without copying and pasting existing code (evidenced through my 64-bit only re-write in this same directory)
// 2. To prove I understand what's required of an I2C driver to function within the kernel  (evidenced through this mark-up and my re-write)
// 3. To prove I can take a concrete example, site the reaons for decisions made (from documentation), and reliably perform the same methods learned (evidenced through my writing of the other sensor drivers)

// SPDX-License-Identifier: GPL-2.0-only

/*
 * aht10.c - Linux hwmon driver for AHT10/AHT20 Temperature and Humidity sensors
 * Copyright (C) 2020 Johannes Cornelis Draaijer
 */

// Following 1: https://components101.com/sites/default/files/component_datasheet/AHT10.pdf
// Following 2: https://asairsensors.com/wp-content/uploads/2021/09/Data-Sheet-AHT20-Humidity-and-Temperature-Sensor-ASAIR-V1.0.03.pdf
// Following 3: https://cdn.sparkfun.com/assets/8/a/1/5/0/DHT20.pdf

#include <linux/delay.h>				// Delay routines and sleep routines
#include <linux/hwmon.h>				// Part of lm_sensors, Linux kernel modules for hardware monitoring
#include <linux/i2c.h>					// Definitions for the i2c bus interface
#include <linux/ktime.h>				// nanosecond-resolution time format (data type definitions, declarations, macros, etc.)
#include <linux/module.h>				// Dynamic loading of modules into the kernel
#include <linux/crc8.h>					// Table generators for checksum checks

#define AHT10_MEAS_SIZE		6			// The byte count of returned measurement data (BLUE X's in the ACK of page 10/13 following 1) (AHT10 only)

#define AHT20_MEAS_SIZE		7			// The same as above for the AHT20/DHT20 (page 13/16 following 2 and 11/13 following 3). NOTE: The actual data is the same size as the AHT10, the last byte is for the CRC check
#define AHT20_CRC8_POLY		0x31			// See below
/* page 12/16 following 1 and page 10/13 following 3
 * The CRC is labeled as... CRC [7:0] = 1 + (X^4) + (X^5) + (X^8)
 * This CRC is indicating 1 = (X^0) and the other explicitly mentioned bits in the byte (4,5,8) should also be 1
 * So the byte looks like... 1 0001 1001. BUT, CRC's are usually ordered highest to lowest, so it's actually... 1 0011 0001.
 * This is nine-bits because 8-bit CRC needs a degree-8 polynomial, which requires 9-bits.
 * The first bit (X^8) can be dropped because CRC is polynomial long division over GF(2), where subtraction is XOR, and the remainder is the CRC.
 * Long division shifts the register left, and if the bit that fell off the top was 1, subtraction (XOR) is applied to the divisor.
 * The divisor's top term, (X^8), is ALWAYS the bit that falls off the top and... XOR 1 = 0, so it always cancels. Since this is ALWAYS the case, the XOR doesn't need to be stored.
 * This means the CRC is always 0011 0001 which can be converted to hex 0x31.
 */

/*
 * Poll intervals (in milliseconds)
 */
#define AHT10_DEFAULT_MIN_POLL_INTERVAL	2000		// Minimum amount of time between polls (requests of data) from the sensor (page 6/13 section 2.2 following 1)
#define AHT10_MIN_POLL_INTERVAL		2000		// Same as the above

/*
 * I2C command delays (in microseconds)
 */
#define AHT10_MEAS_DELAY	80000			// Time to wait as the measurement is taken
#define AHT10_CMD_DELAY		350000			// Time between the acceptence of commands from the controlling device
#define AHT10_DELAY_EXTRA	100000			// Extra time to be added (likely for initialization after power-on)

/*
 * Command bytes
 */
#define AHT10_CMD_INIT	0b11100001			// Command byte used to initialize the sensor (AHT10 only)
#define AHT10_CMD_MEAS	0b10101100			// Command byte used to request a temp/ humidity measurement
#define AHT10_CMD_RST	0b10111010			// Command byte used to soft-reset the sensor (restart without disconnecting power)

#define AHT20_CMD_INIT	0b10111110			// Command byte used to initialize the sensor (AHT20 only)

#define DHT20_CMD_INIT	0b01110001			// Command byte used to initialize the sensor (DHT20 only)

/*
 * Flags in the answer byte/command
 */
#define AHT10_CAL_ENABLED	BIT(3)			// Calibration bit (1=calibrated and 0=in measurement state/ idle)
#define AHT10_BUSY		BIT(7)			// Busy indication bit (1=busy, 0=in measurement state/ idle)
#define AHT10_MODE_NOR		(BIT(5) | BIT(6))	// 00: Measures once and waits for another manual request (AHT10 only, the other sensors wait for manual requests)
#define AHT10_MODE_CYC		BIT(5)			// 01: Measures sensors automatically at regular intervals (also AHT10 only)
#define AHT10_MODE_CMD		BIT(6)			// 1X (i.e. 10 or 11): In command mode, waiting for commands (also AHT10 only)

#define AHT10_MAX_POLL_INTERVAL_LEN	30		// Left unused, just defined. I'm not sure what it's for.

enum aht10_variant { aht10, aht20, dht20};		// Enumerated constants (making for easier to read code), aht10=0, aht20=1, dht20=2

static const struct i2c_device_id aht10_id[] = {	// Struct of i2c_device_id's including the names and driver_data references devices send to the kernel, telling it what driver to use. Legacy
	{ .name = "aht10", .driver_data = aht10 },
	{ .name = "aht20", .driver_data = aht20 },
	{ .name = "dht20", .driver_data = dht20 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, aht10_id);			// Declaration of the device table using the aht10_id i2c_device_id struct. Exporting the table to userspace.

static const struct of_device_id aht10_of_match[] = {			// Similar as the i2c_device_id above, but matches the device to the driver using its Device Tree. Having both ensure legacy and modern compatability.
	{ .compatible = "aosong,aht10", .data = (void *)aht10 },
	{ .compatible = "aosong,aht20", .data = (void *)aht20 },
	{ .compatible = "aosong,dht20", .data = (void *)dht20 },
	{}
};
MODULE_DEVICE_TABLE(of, aht10_of_match);				// Similar to above. Declares the device table, exporting it to userspace

/** They explained it for me below... but I'll add the following: https://docs.kernel.org/6.0/i2c/writing-clients.html#extra-client-data
 *   struct aht10_data - All the data required to operate an AHT10/AHT20 chip
 *   @client: the i2c client associated with the AHT10/AHT20
 *   @min_poll_interval: the minimum poll interval
 *                   While the poll rate limit is not 100% necessary,
 *                   the datasheet recommends that a measurement
 *                   is not performed too often to prevent
 *                   the chip from warming up due to the heat it generates.
 *                   If it's unwanted, it can be ignored setting it to
 *                   it to 0. Default value is 2000 ms
 *   @previous_poll_time: the previous time that the AHT10/AHT20
 *                        was polled
 *   @temperature: the latest temperature value received from
 *                 the AHT10/AHT20
 *   @humidity: the latest humidity value received from the
 *              AHT10/AHT20
 *   @crc8: crc8 support flag
 *   @meas_size: measurements data size
 *   @init_cmd: Initialization command
 */

struct aht10_data {
	struct i2c_client *client;
	ktime_t min_poll_interval;
	ktime_t previous_poll_time;
	int temperature;
	int humidity;
	bool crc8;
	unsigned int meas_size;
	u8 init_cmd;			// Interestingly, the following (https://stackoverflow.com/questions/26879008/difference-between-u8-uint8-t-u8-and-be8) states u8 is likely used in place of uint8_t to accomodate kernels written prior to uint8_t's existence in C
};

/*
 * aht10_init() - Initialize an AHT10/AHT20 chip
 * @data: the data associated with this AHT10/AHT20 chip
 * Return: 0 if successful, 1 if not
 */
static int aht10_init(struct aht10_data *data)
{
	const u8 cmd_init[] = {data->init_cmd, AHT10_CAL_ENABLED | AHT10_MODE_CYC,
			       0x00};							// cmd_init 8-bit integer list containing the initialize command byte, the result of BIT(3) | BIT(5), byte of 0's
	int res;									// Should return the number of bytes read from the device on the i2c bus, else returns errno. Stands for "response"
	u8 status;									// 8-bit int used to store data read from the device on the i2c bus
	struct i2c_client *client = data->client;
	
	res = i2c_master_send(client, cmd_init, sizeof(cmd_init));			// From https://www.kernel.org/doc/html/latest/driver-api/i2c.html#c.i2c_master_send, sends cmd_init to the i2c_client client (size of the data sent must be included)
	if (res < 0)									// If an errno was returned, return it back to the calling function
		return res;

	usleep_range(AHT10_CMD_DELAY, AHT10_CMD_DELAY +
		     AHT10_DELAY_EXTRA);						// Wait for the initialization to complete (wait AT LEAST 0.35 seconds but NO MORE than 0.45 seconds for a response. usleep_range is preferred because the sleep can end at any time between the two provided microsecond ranges instead of hogging the CPU to ensure the wait time is EXACTLY the given microseconds. More info here https://docs.kernel.org/timers/delay_sleep_functions.html

	res = i2c_master_recv(client, &status, 1);					// issues an i2c message requesting data, requests (1 byte) of data from i2c_client client which is stored in the buffer &status. If anything is received besides 1, return the number as a negative
	if (res != 1)
		return -ENODATA;

	if (status & AHT10_BUSY)							// If the returned status response is 1 (i.e. status=1 AND BIT(7)=1) the sensor is busy and -1 should be returned
		return -EBUSY;

	return 0;									// The sensor is initialized
}

/*
 * aht10_polltime_expired() - check if the minimum poll interval has
 *                                  expired
 * @data: the data containing the time to compare
 * Return: 1 if the minimum poll interval has expired, 0 if not
 */
static int aht10_polltime_expired(struct aht10_data *data)
{
	ktime_t current_time = ktime_get_boottime();					// Gets the current timestamp BUT does not stop during suspend
	ktime_t difference = ktime_sub(current_time, data->previous_poll_time);		// current_time - previous_poll_time = time since last poll

	return ktime_after(difference, data->min_poll_interval);			// Returns a boolean to ensure the time since the last poll is >= to minimum time between polls (~2 seconds)
}

DECLARE_CRC8_TABLE(crc8_table);								// From https://github.com/torvalds/linux/blob/master/include/linux/crc8.h, creates an empty crc8 table

/*
 * crc8_check() - check crc of the sensor's measurements
 * @raw_data: data frame received from sensor(including crc as the last byte)
 * @count: size of the data frame
 * Return: 0 if successful, 1 if not
 */
static int crc8_check(u8 *raw_data, int count)
{
	/*
	 * crc calculated on the whole frame(including crc byte) should yield
	 * zero in case of correctly received bytes
	 */
	return crc8(crc8_table, raw_data, count, CRC8_INIT_VALUE);			// Calculates the crc8 using the provided crc8_table and the pointer to the raw_data buffer (measured in size by count), returning the crc8 value
}

/*
 * aht10_read_values() - read and parse the raw data from the AHT10/AHT20
 * @data: the struct aht10_data to use for the lock
 * Return: 0 if successful, 1 if not
 */
static int aht10_read_values(struct aht10_data *data)
{
	const u8 cmd_meas[] = {AHT10_CMD_MEAS, 0x33, 0x00};				// Measure command built as a u8 list containing the measure bit, the last two bytes (0x33=00110011 and 0x00=00000000) are fixed values. They MUST be sent along with the measure command but don't have any particular purpose for this driver beyond being required by the sensor. following 1 page 10/13 has the diagram this command was modled off of. The I2C+write byte at the start of the Trigger Measurement Data diagram is an example address, the most important part is the last byte, 0, indicating a write action (send)
	u32 temp, hum;									// 32-bit unsigned ints used to store the temperature and humidity data
	int res;									// int used to store the response length (in bytes) returned from the sensor (anything <0 is an errno) 
	u8 raw_data[AHT20_MEAS_SIZE];							// list of 7 (AHT20_MEAS_SIZE) 8-bit unsigned int's (used to store the returned data from the sensor)
	struct i2c_client *client = data->client;					// Generation of the i2c_client client from the data struct passed into the function

	if (!aht10_polltime_expired(data))						// If statement expecting a number greater than 0 indicating the minimum poll time is not being exceeded
		return 0;

	res = i2c_master_send(client, cmd_meas, sizeof(cmd_meas));			// Sends the measurement command (expected size of cmd_meas) to the i2c_client client
	if (res < 0)									// If the response size is less than 0 an error occurred
		return res;

	usleep_range(AHT10_MEAS_DELAY, AHT10_MEAS_DELAY + AHT10_DELAY_EXTRA);		// Wait AT LEAST 0.35 seconds but NO MORE than 0.45 seconds for a response

	res = i2c_master_recv(client, raw_data, data->meas_size);			// Receive a response of data->meas_size bytes from i2c_client client and store it in raw_data
	if (res != data->meas_size) {							// If the returned response size does not match what is expected...
		if (res >= 0)								// ... Return stating there was no data...
			return -ENODATA;
		return res;								// ... or the actual size returned
	}

	if (data->crc8 && crc8_check(raw_data, data->meas_size))			// If the crc8 check (performed on the u8 list raw_data, size of data->meas_size, does not pass or data->crc8 is 0 return a negative error number
		return -EIO;
											// As outlined in following 1 page 10/13 the returned data is 0=status, 1=humidity_data, 2=humidity_data, 3=humidity_dataANDtemperature_data, 4=temperature_data, 5=temperature 
	hum =   ((u32)raw_data[1] << 12u) |
		((u32)raw_data[2] << 4u) |
		((raw_data[3] & 0xF0u) >> 4u);						// Because of the above, it can be assumed the total bit size is (5(bytes)*8(bits))/2(pieces_of_data)=20 bits. So the bytes received are ordered to their most significant positions.
											// The last byte has the later half (nibble) is ignored (set to 0) because it belongs to the temperature reading. Then all u32-ints are OR'ed to get the actual reading, like so...
											// Imagine raw_data[1]=0xA5, raw_data[2]=0x3C, and raw_data[3]=0x9F. A bunch of bytes that then need to be transformed into 32-bit uints or else they'll lose bits when shifted. So, then... 
											// 0xA5 << 12u 		= 0000 0000 0000 1010 0101 0000 0000 0000
											// 0x3C << 4u  		= 0000 0000 0000 0000 0000 0011 1100 0000
											// 0x9F & 0xF0u >> 4u	= 0000 0000 0000 0000 0000 0000 0000 1001
											// When OR'ed they equal...
											// 0000 0000 0000 1010 0101 0011 1100 1001 = 0xA53C9 = 676809

	temp =  ((u32)(raw_data[3] & 0x0Fu) << 16u) |
		((u32)raw_data[4] << 8u) |
		raw_data[5];								// Similar to the above but for the temperature. The values pushed are +4-bits compared to humidity because the first piece of data is a half-byte.
											// So, keeping in line with the above... raw_data[3]=0x9F, raw_data[4]=0xEC, raw_data[5]=0x9A
											// NOTE: These (and those above) are made up hexes, if these were real the sensor would be reporting well out of it's feasible range)
											// 0x9F & 0x0Fu << 16u	= 0000 0000 0000 1111 0000 0000 0000 0000
											// 0xEC << 8u		= 0000 0000 0000 0000 1110 1100 0000 0000
											// 0x9A			= 0000 0000 0000 0000 0000 0000 1001 1010
											// When OR'ed they equal...
											// 0000 0000 0000 1111 1110 1100 1001 1010 = 0xFEC9A = 1043610

	temp = ((temp * 625) >> 15u) * 10;						// Temparature is calculated like so (for a deeper explanation of why it's done in this way instead of (temp >> 20) * 200 - 50, like the datasheet states, see the humidity explanation below
											// 1043610 * 625 = 652256250 = 0010 0110 1110 0000 1010 0011 1111 1010
											// 652256250 >> 15u 	     = 0000 0000 0000 0000 0100 1101 1100 0001 = 19905
											// 19905 * 10 = 199050
											// NOTE: This is only the calculation for ((Stemp / (2^20)) * 200), as seen in following 1 page 11/13, the -50 is performed below the humidity calculation.

	hum = ((hum * 625) >> 16u) * 10;						// Humidity is calculated like so...
											// 676809 * 625 = 423005625 = 0001 1001 0011 0110 1000 1101 1011 1001
											// 423005625 >> 16u 	    = 0000 0000 0000 0000 0001 1001 0011 0110 = 65536 (plus 0.5536, but this is an int) (effectively dividing by 2^16)
											// 6454 * 10 = 64540
											// The driver is done is written in this way becaues humidity is reported in thousandths of a percent in hwmon (64540 = 64.54%)
											// Performing hum >> 20u would basically always return 0 (because fractions are discarded in ints) and multiplying by 100,000 first would overflow the 32-bits
											// So the calculation was changed to 100,000 / 2^20 = 6250 / 2^26 = (625 * 10) / 2^16

	data->temperature = (int)temp - 50000;						// Similar to the reasoning above, hwmon performs it's calculations in millidegrees Celsius, so the -50 is actually (-50 * 1000(milli))=-50000
											// This brings the total to 149050, which is reported as 149.05C. The temperature is then stored in the data struct!
	data->humidity = hum;								// The data struct now has the humidity data stored!
	data->previous_poll_time = ktime_get_boottime();				// Setting the previous_poll_time of the sensor's data struct to the current time

	return 0;
}

// The above bitwise calculations were performed using a hex to decimal/ binary convertor and a C program acquired from... https://stackoverflow.com/questions/9280654/c-printing-bits

/*
 * aht10_interval_write() - store the given minimum poll interval.
 * Return: 0 on success, -EINVAL if a value lower than the
 *         AHT10_MIN_POLL_INTERVAL is given
 */
static ssize_t aht10_interval_write(struct aht10_data *data,
				    long val)
{
	data->min_poll_interval = ms_to_ktime(clamp_val(val, 2000, LONG_MAX));		// Sets the absolute minimum time possible between polls (2 seconds is the recommended)
											// ms_to_ktime (https://github.com/torvalds/linux/blob/master/include/linux/ktime.h): Converts millisecond value to ktime value
											// clamp_val (https://manpages.debian.org/testing/linux-manual-4.8/clamp_val.9.en.html): Returns val as either val, 2000 (if val is lower), or LONG_MAX (if val is higher than 2147483647)
											// LONG_MAX (https://cplusplus.com/reference/climits/)
	return 0;
}

/*
 * aht10_interval_read() - read the minimum poll interval
 *                            in milliseconds
 */
static ssize_t aht10_interval_read(struct aht10_data *data,
				   long *val)
{
	*val = ktime_to_ms(data->min_poll_interval);					// Reads the minimum poll interval from the data struct in milliseconds
	return 0;
}

/*
 * aht10_temperature1_read() - read the temperature in millidegrees
 */
static int aht10_temperature1_read(struct aht10_data *data, long *val)
{
	int res;									// Response variable

	res = aht10_read_values(data);							// Response variable stored from temperature read in case error is returned
	if (res < 0)
		return res;

	*val = data->temperature;							// Sets the long pointer val to the temperature read from aht10_read_values
	return 0;
}

/*
 * aht10_humidity1_read() - read the relative humidity in millipercent
 */
static int aht10_humidity1_read(struct aht10_data *data, long *val)			// Effectively the same as aht10_temperature1_read but for the humidity
{
	int res;

	res = aht10_read_values(data);
	if (res < 0)
		return res;

	*val = data->humidity;
	return 0;
}
											// Returns file attribute permissions based on the type of the sensor
static umode_t aht10_hwmon_visible(const void *data, enum hwmon_sensor_types type,	// CTRL+F'ed is_visible at https://www.kernel.org/doc/html/v5.18/hwmon/hwmon-kernel-api.html
				   u32 attr, int channel)				// Returns the file mode for each supported attribute (REQUIRED BY hwmon)
{
	switch (type) {									// List of types can be found at the link above under "Supported sensor types are"
	case hwmon_temp:								// Temperature sensor (Empty case falls through to next... Humidity)
	case hwmon_humidity:								// Humidity sensor (Permissions are found under "Driver-provided sysfs attributes" in the link above
		return 0444;								// 0444 = Read Only
	case hwmon_chip:								// A virtual sensor type (describes attributes not bound to a specific input/ output)
		return 0644;								// 0644 = Read and Write
	default:
		return 0;
	}
}

static int aht10_hwmon_read(struct device *dev, enum hwmon_sensor_types type,		// hwmon API used to return the sensor readings
			    u32 attr, int channel, long *val)
{
	struct aht10_data *data = dev_get_drvdata(dev);					// From https://www.kernel.org/doc/html/v5.7/hwmon/hwmon-kernel-api.html...
											// retrieves the pointer to the local driver data set with dev_set_drvdata

	switch (type) {									// Switches on the sensor type accessed
	case hwmon_temp:
		return aht10_temperature1_read(data, val);				// Acquires temperature recorded from the sensor
	case hwmon_humidity:
		return aht10_humidity1_read(data, val);					// Same as above but for humidity
	case hwmon_chip:
		return aht10_interval_read(data, val);					// Returns the minimum wait time between reads of data
	default:
		return -EOPNOTSUPP;							// Operation not supported (https://www.man7.org/linux/man-pages/man3/errno.3.html)
	}
}

static int aht10_hwmon_write(struct device *dev, enum hwmon_sensor_types type,		// Writes to the sensor
			     u32 attr, int channel, long val)
{
	struct aht10_data *data = dev_get_drvdata(dev);					// Acquires the sensor's local driver data pointer and attaches it to the hwmon device

	switch (type) {
	case hwmon_chip:
		return aht10_interval_write(data, val);					// Edits the minimum poll interval of the sensor based on the submitted value
	default:
		return -EOPNOTSUPP;							// Otherwise, operation not supported
	}
}

static const struct hwmon_channel_info * const aht10_info[] = {				// Also taken from: https://www.kernel.org/doc/html/latest/hwmon/hwmon-kernel-api.html
	HWMON_CHANNEL_INFO(chip, HWMON_C_UPDATE_INTERVAL),				// Tells hwmon the C_UPDATE_INTERVAL of the device (time, milliseconds, between updates to the sensors readings)
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT),					// Tells hwmon the sensor supports reading temperature
	HWMON_CHANNEL_INFO(humidity, HWMON_H_INPUT),					// Tells hwmon the sensor supports reading humidity
	NULL,
};

static const struct hwmon_ops aht10_hwmon_ops = {					// Performs the three functions above and writes them into the hwmon_ops struct (options of actions performable on the chip)
	.is_visible = aht10_hwmon_visible,
	.read = aht10_hwmon_read,
	.write = aht10_hwmon_write,
};

static const struct hwmon_chip_info aht10_chip_info = {					// Sets the chip info for hwmon; the read/write/visibility options and the general capabilities (info) of the chip
	.ops = &aht10_hwmon_ops,
	.info = aht10_info,
};

static int aht10_probe(struct i2c_client *client)					// First thing run when the kernel matches the device (sensor) to this driver
{
	enum aht10_variant variant = (uintptr_t)i2c_get_match_data(client);		// Matches the sensor connected to the I2C bus with the enumarted list aht10_variant (aht10,aht20,dht20)
	struct device *device = &client->dev;						// Creates a device struct (https://www.kernel.org/doc/html/latest/driver-api/driver-model/device.html) based on the device client's device (includes parent, name, bus_id, and bus (as found here: https://www.kernel.org/doc/html/latest/driver-api/driver-model/device.html))
	struct device *hwmon_dev;							// Creates a hwmon_dev device pointer for use in the sensor's registration with hwmon at the end of the probe function
	struct aht10_data *data;							// Struct that holds all extra data for the sensor (top of the file)
	int res;									// Response code holder

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))			// Confirms the device is capable of I2C functionality (more info here: https://www.kernel.org/doc/html/v6.2/i2c/functionality.html)
		return -ENOENT;

	data = devm_kzalloc(device, sizeof(*data), GFP_KERNEL);				// Allocates memory for the extra data (data) and assigns it to the device (device) so when the device is removed the data is deallocated. Basically kzalloc but the data is managed by the device/ kernel instead of needing to be freed manually: https://stackoverflow.com/questions/12256986/what-is-the-difference-between-devm-kzalloc-and-kzalloc-in-linux-driver-prog
	if (!data)									// If the memory can't be allocated
		return -ENOMEM;

	data->min_poll_interval = ms_to_ktime(AHT10_DEFAULT_MIN_POLL_INTERVAL);		// Sets the minimum poll interval in ktime based on the milliseconds set by AHT10_DEFAULT_MIN_POLL_INTERVAL (2000 milliseconds)
	data->client = client;								// Records the I2C client address this data is bound to

	switch (variant) {								// Determines the rest of the data's variables based on the sensor itself
	case aht20:
		data->meas_size = AHT20_MEAS_SIZE;					// The size (in bytes) returned by the sensor on the measurement command (7 bytes, one status byte, five data, and one crc data) 
		data->crc8 = true;							// Confirming CRC8 checks CAN be performed on the returned data
		crc8_populate_msb(crc8_table, AHT20_CRC8_POLY);				// Generates the CRC8 polynomial using the AHT20_CRC8_POLY and puts it into a crc8_table
		data->init_cmd = AHT20_CMD_INIT;					// Stores the intialization command on the sensor
		break;
	case dht20:
		data->meas_size = AHT20_MEAS_SIZE;					// Same as AHT20
		data->crc8 = true;							// Same as AHT20
		crc8_populate_msb(crc8_table, AHT20_CRC8_POLY);				// Same as AHT20
		data->init_cmd = DHT20_CMD_INIT;					// Same reason as AHT20 but with the DHT20 initialization command
		break;
	default:
		data->meas_size = AHT10_MEAS_SIZE;					// Only records the size (in bytes) of the returned measurement data from the sensor (6 bytes, one status and five data)
		data->init_cmd = AHT10_CMD_INIT;					// Stores the initialization command of the sensor
		break;
	}

	res = aht10_init(data);								// Runs the initialization command on the sensor device
	if (res < 0)
		return res;

	res = aht10_read_values(data);							// Requests a read value for the temperature and humidity from the sensor
	if (res < 0)
		return res;
											// Registers a hardware monitoring device using the device, name of the client, data struct, and general chip info (file permissions, read/ write process, etc.)
	hwmon_dev = devm_hwmon_device_register_with_info(device,			
							 client->name,
							 data,
							 &aht10_chip_info,
							 NULL);

	return PTR_ERR_OR_ZERO(hwmon_dev);						// Returns the negative error code if ptr is an error pointer, otherwise returning 0
}

static struct i2c_driver aht10_driver = {						// Creates the aht10_driver struct used to register it as an i2c driver module with kernel
	.driver = {									// Driver name and table (device tree, legacy method) to match devices to
		.name = "aht10",
		.of_match_table = aht10_of_match,
	},
	.probe      = aht10_probe,							// Probe function to run on device association with the driver
	.id_table   = aht10_id,								// Device table (modern method) used to determine if a device's supplied ID should associate it this driver
};

module_i2c_driver(aht10_driver);							// Initialization of the driver when the module is inserted/ kernel is booted

MODULE_AUTHOR("Johannes Cornelis Draaijer <jcdra1@gmail.com>");				// Licensing and authorship information (usually required to preven the module from tainting the kernel)
MODULE_DESCRIPTION("AHT10/AHT20 Temperature and Humidity sensor driver");
MODULE_VERSION("1.0");
MODULE_LICENSE("GPL v2");
