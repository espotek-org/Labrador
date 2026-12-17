#include "o1buffer.h"
#include "logging_internal.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <algorithm>

#include "uartstyledecoder.h"


//TODO: incorporate mostRecentAddressPaused into getSinceLast?

//o1buffer is an object that has o(1) access times for its elements.
//At the moment it's basically an array, but I'm keeping it as an object so it can be changed to something more memory efficient later.
//See isobuffer in github.com/espotek-org/labrador for an example of a much more compact (RAM-wise) buffer.
o1buffer::o1buffer(double sps)
{
    buffer = (int *) (malloc(sizeof(int)*NUM_SAMPLES_PER_CHANNEL));
    buffer_paused = (int *) (malloc(sizeof(int)*NUM_SAMPLES_PER_CHANNEL));
    buffer_daq = (int *) (malloc(sizeof(int)*NUM_SAMPLES_PER_CHANNEL));
    m_samples_per_second = sps;
    m_uart_decoder = new uartStyleDecoder(this);
}

o1buffer::~o1buffer(){
    free(buffer);
    free(buffer_paused);
    free(buffer_daq);
    delete m_uart_decoder;
}

int o1buffer::reset(bool hard){
    mostRecentAddress = 0;
    total_samples_added = 0;
    stream_index_at_last_call = 0;
    if(!m_virtual_transform_settings.is_paused) view_origin_valid = false;
    if(hard){
        for (int i=0; i<NUM_SAMPLES_PER_CHANNEL; i++){
            buffer[i] = 0;
        }
    }
    return 0;
}


void o1buffer::add(int value, int address){
    //Ensure that the address is not too high.
    if(address >= NUM_SAMPLES_PER_CHANNEL){
        address = address % NUM_SAMPLES_PER_CHANNEL;
    }
    if(address<0){
        LIBRADOR_LOG(LOG_ERROR, "ERROR: o1buffer::add was given a negative address\n");
    }
    //Assign the value
    buffer[address] = value;
    updateMostRecentAddress(address);
    total_samples_added++;
}

int o1buffer::addVector(int *firstElement, int numElements){
    int currentAddress = mostRecentAddress;

    for(int i=0; i< numElements; i++){
        currentAddress = (currentAddress + 1) % NUM_SAMPLES_PER_CHANNEL;
        add(firstElement[i], currentAddress);
    }
    return 0;
}

int o1buffer::addVector(unsigned char *firstElement, int numElements){
    int currentAddress = mostRecentAddress;

    for(int i=0; i< numElements; i++){
        currentAddress = (currentAddress + 1) % NUM_SAMPLES_PER_CHANNEL;
        add(firstElement[i], currentAddress);
    }
    return 0;
}

int o1buffer::get(int address, bool daq){
    int *read_buffer;
    if(daq) {
        read_buffer = buffer_daq;
    } else if(m_virtual_transform_settings.is_paused) {
        read_buffer = buffer_paused;
    } else {
        read_buffer = buffer;
    }

    //Ensure that the address is not too high.
    if(address >= NUM_SAMPLES_PER_CHANNEL){
        address = address % NUM_SAMPLES_PER_CHANNEL;
    }
    if(address<0){
        LIBRADOR_LOG(LOG_ERROR, "ERROR: o1buffer::get was given a negative address\n");
    }
    //Return the value
    return read_buffer[address];
}

inline void o1buffer::updateMostRecentAddress(int newAddress){
    mostRecentAddress = newAddress;
}

//This function places samples in a buffer than can be plotted on the streamingDisplay.
//A small delay, is added in case the packets arrive out of order.
std::vector<double> *o1buffer::getMany_double(int numToGet, double interval_samples, int delay_samples, int filter_mode, bool twelve_bit_multimeter, bool daq){
    std::vector<double>* outvec;
    if(daq) {
        outvec = &convertedStream_double_daq;
    } else {
        outvec = &convertedStream_double;
    }
    //Resize the vector
    outvec->resize(numToGet);

    //Copy raw samples out.
    int tempAddress;
    double window_mean;

    if(m_virtual_transform_settings.is_ac)
    {
        tempAddress = (daq ? mostRecentAddressDAQ : (m_virtual_transform_settings.is_paused ? mostRecentAddressPaused : mostRecentAddress)) - delay_samples - round(interval_samples*numToGet/2.);
        if(tempAddress < 0)
            tempAddress += NUM_SAMPLES_PER_CHANNEL;
        window_mean = get_filtered_sample(tempAddress, 1, round(interval_samples * numToGet), twelve_bit_multimeter, daq);
    }

    for(int i=0;i<numToGet;i++){
        tempAddress = (daq ? mostRecentAddressDAQ : (m_virtual_transform_settings.is_paused ? mostRecentAddressPaused : mostRecentAddress)) - delay_samples - round(interval_samples * i);
        if(tempAddress < 0){
            tempAddress += NUM_SAMPLES_PER_CHANNEL;
        }
        double *data = outvec->data();
        if(m_virtual_transform_settings.is_ac)
            data[i] = m_virtual_transform_settings.gain * (get_filtered_sample(tempAddress, 0, round(interval_samples), twelve_bit_multimeter, daq) - window_mean) + m_virtual_transform_settings.offset;
        else
            data[i] = m_virtual_transform_settings.gain * get_filtered_sample(tempAddress, filter_mode, round(interval_samples), twelve_bit_multimeter, daq) + m_virtual_transform_settings.offset;
//         outvec->replace(i, buffer[tempAddress]);
    }
    return outvec;
}

//Reads each int as 8 bools.  Upper 3 bytes are ignored.
std::vector<double> *o1buffer::getMany_singleBit(int numToGet, double interval_subsamples, int delay_subsamples, bool daq){
    std::vector<double>* outvec;
    if(daq) {
        outvec = &convertedStream_double_daq;
    } else {
        outvec = &convertedStream_double;
    }
    //Resize the vector
    outvec->resize(numToGet);

    //Copy raw samples out.
    int tempAddress;
    int subsample_current_delay;
    uint8_t mask;
    double *data = outvec->data();
    int tempInt;

    for(int i=0;i<numToGet;i++){
        subsample_current_delay = delay_subsamples + round(interval_subsamples * i);
        tempAddress = (daq ? mostRecentAddressDAQ : (m_virtual_transform_settings.is_paused ? mostRecentAddressPaused : mostRecentAddress)) - subsample_current_delay / 8;
        mask = 0x01 << (subsample_current_delay % 8);
        if(tempAddress < 0){
            tempAddress += NUM_SAMPLES_PER_CHANNEL;
        }
        tempInt = get(tempAddress, daq);
        data[i] = (((uint8_t)tempInt) & mask) ? 1. : 0.;
        data[i] = data[i] * m_virtual_transform_settings.gain + m_virtual_transform_settings.offset;
    }
    return outvec;
}

std::vector<double> *o1buffer::getSinceLast(int feasible_window_begin, int feasible_window_end, int interval_samples, int filter_mode, bool twelve_bit_multimeter){

    //Calculate what sample the feasible window begins at
    //printf_debugging("o1buffer::getSinceLast()\n")
    int feasible_start_point = mostRecentAddress - feasible_window_begin;
    if(feasible_start_point < 0){
        feasible_start_point += NUM_SAMPLES_PER_CHANNEL;
    }

    //Work out whether or not we're starting from the feasible window or the last point
    int actual_start_point;
    if(distanceFromMostRecentAddress(feasible_start_point) > distanceFromMostRecentAddress(stream_index_at_last_call + interval_samples)){
        actual_start_point = stream_index_at_last_call + interval_samples;
    } else {
        actual_start_point = feasible_start_point;
    }

    //Work out how much we're copying
    int actual_sample_distance = distanceFromMostRecentAddress(actual_start_point) - distanceFromMostRecentAddress(mostRecentAddress - feasible_window_end);
    int numToGet = actual_sample_distance/interval_samples;
    //printf_debugging("Fetching %d samples, starting at index %d with interval %d\n", numToGet, actual_start_point, interval_samples);

    //Set up the buffer
    convertedStream_double.resize(numToGet);

    //Copy raw samples out.
    int tempAddress = stream_index_at_last_call;
    for(int i=0;i<numToGet;i++){
        tempAddress = actual_start_point + (interval_samples * i);
        if(tempAddress >= NUM_SAMPLES_PER_CHANNEL){
            tempAddress -= NUM_SAMPLES_PER_CHANNEL;
        }
        double *data = convertedStream_double.data();
        if(m_virtual_transform_settings.is_ac)
            data[numToGet-1-i] = m_virtual_transform_settings.gain * (get_filtered_sample(tempAddress, 0, interval_samples, twelve_bit_multimeter) - get_filtered_sample(tempAddress, 1, actual_sample_distance, twelve_bit_multimeter)) + m_virtual_transform_settings.offset;
        else
            data[numToGet-1-i] = m_virtual_transform_settings.gain * get_filtered_sample(tempAddress, filter_mode, interval_samples, twelve_bit_multimeter) + m_virtual_transform_settings.offset;
        //convertedStream_double.replace(i, buffer[tempAddress]);
    }

    //update stream_index_at_last_call for next call
    stream_index_at_last_call = tempAddress;

    return &convertedStream_double;
}

int o1buffer::distanceFromMostRecentAddress(int index){
    //Standard case.  buffer[NUM_SAMPLES_PER_CHANNEL] not crossed between most recent and index's sample writes.
    if(index < mostRecentAddress){
        return mostRecentAddress - index;
    }

    //Corner case.  buffer[NUM_SAMPLES_PER_CHANNEL] boundary has been crossed.
    if(index > mostRecentAddress){
        //Two areas.  0 to mostRecentAddress, and index to the end of the buffer.
        return mostRecentAddress + (NUM_SAMPLES_PER_CHANNEL - index);
    }

    //I guess the other corner case is when the addresses are the same.
    return 0;
}

//replace with get_filtered_sample
double o1buffer::get_filtered_sample(int index, int filter_type, int filter_size, bool twelve_bit_multimeter, bool daq){
    double accum = 0;
    int currentPos = index - (filter_size / 2);
    int end = currentPos + filter_size;
    int *read_buffer;
    if(daq) {
        read_buffer = buffer_daq;
    } else if(m_virtual_transform_settings.is_paused) {
        read_buffer = buffer_paused;
    } else {
        read_buffer = buffer;
    }

    switch(filter_type){
        case 0: //No filter
//             buffer[index];
            return sampleConvert(read_buffer[index], twelve_bit_multimeter);
        case 1: //Moving Average filter
            if(currentPos < 0){
                currentPos += NUM_SAMPLES_PER_CHANNEL;
            }
            if(end >= NUM_SAMPLES_PER_CHANNEL){
                end -= NUM_SAMPLES_PER_CHANNEL;
            }
            while(currentPos != end){
                accum += read_buffer[currentPos];
                currentPos = (currentPos + 1) % NUM_SAMPLES_PER_CHANNEL;
            }
            return sampleConvert(accum/((double)filter_size), twelve_bit_multimeter);
        break;
        default: //Default to "no filter"
            return (unsigned char) read_buffer[index];
    }
}

double o1buffer::sampleConvert(double sample, bool twelve_bit_multimeter) const {
    double voltageLevel;
    double TOP;

    if(twelve_bit_multimeter){
        TOP = 2048;
    } else TOP = 128;

    voltageLevel = (sample * (vcc/2)) / (frontendGain * kNormalisedScopeGain * TOP);
    if (!twelve_bit_multimeter) voltageLevel += voltage_ref;

    return voltageLevel;
}

int o1buffer::inverseSampleConvert(double voltageLevel, bool twelve_bit_multimeter) const {
    double TOP;

    if(twelve_bit_multimeter){
        TOP = 2048;
    } else TOP = 128;

    if (!twelve_bit_multimeter) voltageLevel -= voltage_ref;

    int sample = round( (voltageLevel * (frontendGain * kNormalisedScopeGain * TOP)) / (vcc/2) );

    return sample;
}

int o1buffer::setPaused(bool is_paused){
    if(!is_paused){
        m_virtual_transform_settings.is_paused = false;
    } else if(!m_virtual_transform_settings.is_paused){
        freeze(total_samples_added);
    }
    return 0;
}

void o1buffer::freeze(uint64_t end){
    end = std::min(end, total_samples_added);
    memcpy(buffer_paused, buffer, sizeof(int)*NUM_SAMPLES_PER_CHANNEL);
    m_frozen_begin = liveBegin();
    m_frozen_end = std::max(end, m_frozen_begin);
    int64_t newest = (int64_t) mostRecentAddress - (int64_t)(total_samples_added - m_frozen_end);
    if(newest < 0) newest += NUM_SAMPLES_PER_CHANNEL;
    mostRecentAddressPaused = (int) newest;
    m_virtual_transform_settings.is_paused = true;
}

uint64_t o1buffer::liveBegin() const {
    return total_samples_added > (uint64_t) NUM_SAMPLES_PER_CHANNEL ? total_samples_added - NUM_SAMPLES_PER_CHANNEL : 0;
}

uint64_t o1buffer::recordBegin() const {
    return m_virtual_transform_settings.is_paused ? m_frozen_begin : liveBegin();
}

uint64_t o1buffer::recordEnd() const {
    return m_virtual_transform_settings.is_paused ? m_frozen_end : total_samples_added;
}

int o1buffer::liveSample(uint64_t k) const {
    int64_t address = (int64_t) mostRecentAddress - (int64_t)(total_samples_added - 1 - k);
    if(address < 0) address += NUM_SAMPLES_PER_CHANNEL;
    return buffer[address];
}

int o1buffer::recordSample(uint64_t k) const {
    if(!m_virtual_transform_settings.is_paused) return liveSample(k);
    int64_t address = (int64_t) mostRecentAddressPaused - (int64_t)(m_frozen_end - 1 - k);
    if(address < 0) address += NUM_SAMPLES_PER_CHANNEL;
    return buffer_paused[address];
}

// The multiples of `interval` from origin + t_min * rate to origin + t_max * rate
// that lie in [begin, end), as the first and last multiple.  Counting from the
// origin keeps the samples picked the same ones relative to the trigger in
// every frame.
static void grid_in_record(double t_min, double t_max, double rate, int64_t interval, int64_t origin,
                           int64_t begin, int64_t end, int64_t &first, int64_t &last){
    const double step = (double) interval;
    first = (int64_t) ceil(std::max(t_min * rate, (double)(begin - origin)) / step);
    last = (int64_t) floor(std::min(t_max * rate, (double)(end - 1 - origin)) / step);
}

void o1buffer::getViewVolts(double t_min, double t_max, double sample_rate_hz, bool twelve_bit_multimeter, std::vector<double> &t, std::vector<double> &v){
    t.clear();
    v.clear();
    const double rate = m_samples_per_second;
    const int64_t interval = std::max<int64_t>(1, llround(rate / sample_rate_hz));
    const int64_t begin = (int64_t) recordBegin(), end = (int64_t) recordEnd();
    int64_t first, last;
    grid_in_record(t_min, t_max, rate, interval, view_origin, begin, end, first, last);

    const double gain = m_virtual_transform_settings.gain, offset = m_virtual_transform_settings.offset;
    m_view_ac_mean = 0;
    if(m_virtual_transform_settings.is_ac && first <= last){
        double sum = 0;
        const int64_t from = view_origin + first * interval, to = view_origin + last * interval;
        for(int64_t k = from; k <= to; k++) sum += recordSample((uint64_t) k);
        m_view_ac_mean = sampleConvert(sum / (double)(to - from + 1), twelve_bit_multimeter);
    }
    for(int64_t i = first; i <= last; i++){
        t.push_back((double)(i * interval) / rate);
        v.push_back(gain * (sampleConvert(recordSample((uint64_t)(view_origin + i * interval)), twelve_bit_multimeter) - m_view_ac_mean) + offset);
    }
}

//Reads each sample as 8 bools, the newest in bit 0.
void o1buffer::getViewBits(double t_min, double t_max, double sample_rate_hz, std::vector<double> &t, std::vector<double> &v) const {
    t.clear();
    v.clear();
    const double rate = m_samples_per_second * 8;
    const int64_t interval = std::max<int64_t>(1, llround(rate / sample_rate_hz));
    const int64_t origin = view_origin * 8;
    int64_t first, last;
    grid_in_record(t_min, t_max, rate, interval, origin, (int64_t) recordBegin() * 8, (int64_t) recordEnd() * 8, first, last);
    for(int64_t i = first; i <= last; i++){
        const int64_t bit = origin + i * interval;
        const bool high = (recordSample((uint64_t)(bit / 8)) >> (7 - bit % 8)) & 1;
        t.push_back((double)(i * interval) / rate);
        v.push_back((high ? 1. : 0.) * m_virtual_transform_settings.gain + m_virtual_transform_settings.offset);
    }
}

int o1buffer::triggerLevel(double shown_volts, bool twelve_bit_multimeter) const {
    return inverseSampleConvert((shown_volts - m_virtual_transform_settings.offset) / m_virtual_transform_settings.gain, twelve_bit_multimeter);
}

int o1buffer::triggerAcOffset(double shown_volts, bool twelve_bit_multimeter) const {
    const double volts = (shown_volts - m_virtual_transform_settings.offset) / m_virtual_transform_settings.gain;
    return inverseSampleConvert(volts + m_view_ac_mean, twelve_bit_multimeter) - inverseSampleConvert(volts, twelve_bit_multimeter);
}

void o1buffer::copy_to_daq(){
    // caller should hold a mutex protection on 'buffer' access
    mostRecentAddressDAQ = mostRecentAddress;
    memcpy(buffer_daq, buffer, sizeof(int)*NUM_SAMPLES_PER_CHANNEL);
}

bool o1buffer::copyWindow(uint64_t start, int num, int *out) const {
    if(num <= 0 || start + (uint64_t) num > total_samples_added) return false;
    if(total_samples_added - start > (uint64_t) NUM_SAMPLES_PER_CHANNEL) return false;

    int64_t behind = (int64_t)(total_samples_added - 1 - start);
    int64_t first = ((int64_t) mostRecentAddress - behind) % NUM_SAMPLES_PER_CHANNEL;
    if(first < 0) first += NUM_SAMPLES_PER_CHANNEL;

    int head = (int) std::min<int64_t>(num, NUM_SAMPLES_PER_CHANNEL - first);
    memcpy(out, buffer + first, sizeof(int) * head);
    if(head < num) memcpy(out + head, buffer, sizeof(int) * (num - head));
    return true;
}

bool o1buffer::getPaused() const {
    return m_virtual_transform_settings.is_paused;
}

void o1buffer::setVirtualTransformSettings(o1buffer::virtual_transform_settings new_virtual_transform_settings){
    setPaused(new_virtual_transform_settings.is_paused);
    m_virtual_transform_settings = new_virtual_transform_settings;
}

void o1buffer::UartDecode()
{
    m_uart_decoder->UartDecode();
}

void o1buffer::setUartDecodeSettings(UartSettings new_settings)
{
    m_uart_decoder->setSettings(new_settings);
}

char * o1buffer::getUart_String(bool* parity_check)
{
    return m_uart_decoder->getString(parity_check);
}
