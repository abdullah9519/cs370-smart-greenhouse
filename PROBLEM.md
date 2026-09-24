# Problem Memo -- Smart Greenhouse

**Team:** Abdullah Alshahrani and Andrew Roberts 

## The User 
Our user is an indoor plant owner who wants an easier way to monitor the
condition of their plants. The device will sit near the plants and monitor
their environment throughout the day, even when the user is away.

## The Problem
The problem is that plant conditions can change during the day without the
owner noticing. The soil may become too dry, the temperature or humidity may
change, or the plant may not get enough light. this can happen when the user is
away for several hours or forgets to check the plant. If the problem is not
noticed, the plant can become unhealthy or damaged.

## Why a Device
A phone app cannot directly measure the soil moisture, temperature, humidity,
and light around the plant by itself. Our Raspberry Pi device will stay next to
the plant and monitor these conditions all the time, even when the user is
sleeping or away from home. The system will also continue working without
depending on the Internet.

## The Sensors
We plan to use a soil moisture sensor, a BME280 temperature and humidity
sensor, and a light sensor. These sensors will work together instead of acting
separately. The system will compare soil moisture with temperature, humidity,
and light conditions to better understand why the plant may be drying out or
not growing well. For example, dry soil together with high temperature and
strong light can indicate that the plant may need attention sooner.

## The Mechanisms
We plan to use Mechanism D, a custom storage layer, to save sensor readings
and plant-condition history so the system can analyze changes over time and
recover safely after a power loss.

We also plan to use Mechanism E, a multi-process architecture, where sensor
processes send data to a main process using IPC. A supervisor will monitor the
processes and restart one if it crashes or stops working.

## The Risk
Our biggest risk is getting reliable soil moisture readings. Low-cost soil
moisture sensors may give inconsistent values depending on the soil and how the
sensor is placed. We will need to calibrate the sensor and test it under known
wet and dry conditions before using the readings in our analysis.