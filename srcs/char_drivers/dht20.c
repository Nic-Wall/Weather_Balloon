// dht20.c - DHT20 Temperature and Humidity sensor driver module

/* The similarities of this driver to the aht10.c in the kernel are not coincidental. This driver was written shortly after
 * marking up the aht10.c. This driver is written to show an understanding of concepts, practice formatting, and practice implementation.
 * Few things are changed besides the exclusion of the aht10/20 portions and the move to 64-bit bitwise math (since this is only expected
 * to be used on a 64-bit rockpro machine.
 * The following datasheet was referenced heavily: https://cdn.sparkfun.com/assets/8/a/1/5/0/DHT20.pdf
 * I've included the page numbers where details were found when possible formatted as (page_found/page_total)
*/

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/crc8.h>
#include <linux/crc8.h>

#define BUSY		BIT(7)						// 0=NOT Busy, 1=Busy	(10/13)
#define CALIBRATION	BIT(3)						// 0=Uncalibrated, 1=Calibrated	(10/13)
#define EXT_DELAY	100000						// Minimum wait (in ms) after power-on before commands will be received	(10/13)
#define INITIALIZE_CMD	0b101110001					// 0x71 on the datasheet	(10/13)
#define MEASURE_CMD	0b10101100					// 0xAC on the datasheet	(10/13)
#define CMD_DELAY	80000						// Time to wait (in ms) between sent commands	(10/13)
#define MEAS_SIZE	7						// Total size (in bytes) of the returned measurement	(11/13)
#define MIN_POLL_TIME	2000						// Minimum time (in ms) between polls (6/13)
#define CRC8_POLY	0x31
/*
 * The CRC8 Poly is calculated like so (10/13)...
 * CRC [7:0] = 1 + (x^4) + (x^5) + (x^8)
 * So, (x^0) = 1 and (x^4), (x^5), and (x^8) are also 1
 * So the byte is... CRC [7:0] = 1 0001 1001, then CRC [0:7] = 1 0011 0001
 * Dropping the first bit because division performed on the polynomial will always drop the top bit (1) and XOR 1 = 0, cancelling.
 * 0011 0001 = 0x31
*/

static const struct i2c_device_id dht20_id[] = {			// Legacy module device table
	{ .name = "dht20", .driver_data = dht20 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, dht20_id);

static const struct of_device_id dht20_of_match[] = {			// Modern module device table (uses device tree)
	{ .compatible = "aosong,dht20", .data = (void*)dht20 },
	{ }
};
MODULE_DEVICE_TABLE(of, dht20_of_match);

struct dht20_data {
	struct i2c_client *client;
	ktime_t min_poll_interval = MIN_POLL_TIME;
	unsigned int meas_size = MEAS_SIZE;
	u8 init_cmd = INITIALIZE_CMD;
	ktime_t previous_poll_time;
	int temperature;
	int humidity;
}

static int dht20_init(struct dht20_data *data) {
	const u8 cmd_init [] = {data->init_cmd, CALIBRATION, 0x00};	// Builds the initilization command
	int res;
	u8 status;
	struct i2c_client *client = data->client;			// Acquiring the i2c client from the data struct to use in sending/ receiving bytes

	res = i2c_master_send(client, cmd_init, sizeof(cmd_init));	// Sending the initialization command
	if (res < 0)
		return res;

	usleep_range(CMD_DELAY, CMD_DELAY + EXT_DELAY);			// Ensuring a response is received anywhere between 80ms and 180ms
	
	res = i2c_master_recv(client, &status, 1);			// Receving the response pertaining to the initialization command and storing it in status
	if (res != 1)
		return -ENODATA;

	if (status & BUSY)						// Anything except 1 will return as a negative error
		return -EBUSY;

	return 0;
}

static int dht20_polltime_expired(struct dht10_data *data) {		// Used to determine if the time between polls is >=2sec (returns True/ False using ktime_after)
	ktime_t current_time = ktime_get_boottime();
	ktime_t different = ktime_sub(current_time, data->previous_poll_time);

	return ktime_after(difference, data->min_poll_interval);
}

DECLARE_CRC8_TABLE(crc8_table);
static int crc8_check(u8 *raw_data, int count) {
	return crc8(crc8_table, raw_data, count, CRC8_INIT_VALUE);
}

static int aht10_read_values(struct dht20_data *data) {
	const u8 cmd_meas[] = {MEASURE_CMD, 0x33, 0x00};
	u64 temp, hum;
	int res;
	u8 raw_data[MEAS_SIZE];
	struct i2c_client *client = data->client;

	if (!dht20_polltime_expired(data))				// Return 0 if it hasn't been 2secs since the last poll time
		return 0;

	res = i2c_master_send(client, cmd_meas, data->meas_size);	// Send the request for a measurement to the sensor
	if (res < 0)							// Returning the response as an error if it's less than 0
		return res;
	
	usleep_range(CMD_DELAY, CMD_DELAY + EXT_DELAY);			// Wait for the measurement to take place

	res = i2c_master_recv(client, raw_data, data->meas_size);	// Receive a response from the measurement
	if (res != data->meas_size) {					// If the received response is not equal to the expected measurement size return an error
		if (res >= 0)
			return -ENODATA;
		return res;
	}

	if (crc8_check(raw_data, data->meas_size))			// Perform the crc8 check on the crc8 polynomial to ensure the data was transmitted properly
		return -EIO;

	hum = 	((u32)raw_data[1] << 12u) |
		((u32)raw_data[2] << 4u) |
		((raw_data[3] & 0xF0u) >> 4u);
	temp =	((u32)(raw_data[3] & 0x0Fu) << 16u) |
		((u32)raw_data[4] << 8u) |
		raw_data[5];
	
	hum = ((hum * 100000) >> 20u);					// Humidity is reported in the thousandths percent in hwmon (100*1000=100000)
	temp = ((temp * (200000-50000) >> 20u);				// Similarly, hwmon performs calculations in millidegrees C, so the 200-50 must be x1000
	
	data->temperature = temp;
	data->humidity = hum;
	data->previous_poll_time = ktime_get_boottime();

	return 0;
}


