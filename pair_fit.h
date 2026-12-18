#pragma once
#include "dsp.h"
#include <complex>

namespace sbsms_live {

struct PairTone {
    double hz=0.,slope=0.;
    std::array<std::complex<double>,2> amplitude{};
};

// A local two-chirp observation for a pair of established tracks. Fit a separate
// complex amplitude per channel and shared frequencies and slopes on the source clock.
template<int Ch> class PairFit {
    using Complex=std::complex<double>;
    using Frame=std::array<Complex,Ch>;
    static constexpr int half=12, count=2*half+1, updates=3;
    static constexpr double bandwidth=.30; // Fraction of the baseband sample rate.
    int rate,step;
    double seconds;
    std::array<double,count> weights;
    std::vector<double> lowpass,cosTaps,sinTaps;
    std::array<std::vector<float>,Ch> samples;
    I64 lastStamp=-1;
    std::array<Frame,count> data;

    void collect(const AudioRing<Ch>& input,I64 stamp,double middle){
        const int radius=3*step, extent=(half+3)*step;
        if(stamp!=lastStamp){
            for(int j=0;j<=2*extent;++j){
                const auto& frame=input[stamp+j-extent];
                for(int c=0;c<Ch;++c)samples[c][j]=frame[c];
            }
            lastStamp=stamp;
        }
        // Even FIR taps let each output share its two side coefficients.
        const double omega=-tau*middle/rate;
        const Complex advance=std::polar(1.,omega);
        Complex tapPhase=1.;
        for(int j=1;j<=radius;++j){
            tapPhase*=advance;
            cosTaps[j]=lowpass[j]*tapPhase.real();
            sinTaps[j]=lowpass[j]*tapPhase.imag();
        }
        Complex phase=std::polar(1.,-omega*half*step);
        const Complex hop=std::polar(1.,omega*step);
        for(int k=0;k<count;++k){
            for(int c=0;c<Ch;++c){
                const float* center=samples[c].data()+k*step+radius;
                double x=lowpass[0]*center[0],y=0.;
                for(int j=1;j<=radius;++j){
                    const double l=center[-j],r=center[j];
                    x+=cosTaps[j]*(r+l);
                    y+=sinTaps[j]*(r-l);
                }
                data[k][c]=phase*Complex(x,y);
            }
            phase*=hop;
        }
    }
    // Normal equations for frequency, chirp rate and a local gain slope per tone.
    static void solve(double (&a)[6][6],double (&v)[6]){
        for(int k=0;k<6;++k)for(int i=k+1;i<6;++i){
            const double l=a[i][k]/a[k][k];
            for(int j=k+1;j<6;++j)a[i][j]-=l*a[k][j];
            v[i]-=l*v[k];
        }
        for(int i=5;i>=0;--i){
            for(int j=i+1;j<6;++j)v[i]-=a[i][j]*v[j];
            v[i]/=a[i][i];
        }
    }
public:
    explicit PairFit(int fs):rate(fs),step(std::max(1,int(std::lround(fs/400.)))),
        seconds(double(half*step)/fs),lowpass(3*step+1),cosTaps(lowpass.size()),sinTaps(lowpass.size()){
        const int radius=3*step;
        double sum=0.;
        for(auto& ch:samples)ch.resize(2*(half+3)*step+1);
        for(int j=0;j<=radius;++j){
            const double win=.5+.5*std::cos(pi*j/radius);
            lowpass[j]=win*(j?std::sin(tau*bandwidth*j/step)/(pi*j):2.*bandwidth/step);
            sum+=(j?2.:1.)*lowpass[j];
        }
        for(auto& h:lowpass)h*=2./sum;
        for(int j=0;j<count;++j)weights[j]=1.-.70*sq(double(j-half)/half);
    }
    bool measure(const AudioRing<Ch>& input,I64 stamp,I64 received,PairTone (&p)[2]){
        const int support=(half+3)*step;
        if(stamp<support || stamp+support>=received)return false;
        const double middle=.5*(p[0].hz+p[1].hz);
        // Reject pairs whose negative-frequency image falls inside the analysis passband.
        const double cutoff=bandwidth*rate/step;
        if(middle+std::min(p[0].hz,p[1].hz)<cutoff ||
           rate-middle-std::max(p[0].hz,p[1].hz)<cutoff)return false;
        collect(input,stamp,middle);
        double energy=0.;
        for(int j=0;j<count;++j)for(int c=0;c<Ch;++c)energy+=weights[j]*std::norm(data[j][c]);
        if(energy<1.e-10)return false;
        // Each local envelope is 1 + tilt*x, with x spanning -1 to 1 around the observation.
        double tilt[2]{};
        for(int iteration=0;iteration<=updates;++iteration){
            double norm[2]{};
            Complex basis[2][count],cross{};
            Frame corr[2]{};
            for(int k=0;k<2;++k){
                const double f=tau*(p[k].hz-middle)*seconds,s=pi*p[k].slope*seconds*seconds;
                Complex phase=std::polar(1.,s-f),inc=std::polar(1.,(f-2.*s)/half+s/(half*half));
                const auto bend=std::polar(1.,2.*s/(half*half));
                for(int j=0;j<count;++j){
                    const double gain=1.+tilt[k]*double(j-half)/half;
                    basis[k][j]=gain*phase;phase*=inc;inc*=bend;
                    norm[k]+=weights[j]*gain*gain;
                    const auto h=std::conj(basis[k][j])*weights[j];
                    for(int c=0;c<Ch;++c)corr[k][c]+=h*data[j][c];
                    if(k==1)cross+=std::conj(h*basis[0][j]);
                }
            }
            const double det=norm[0]*norm[1]-std::norm(cross);
            if(det<.008*norm[0]*norm[1])return false;
            auto project=[&](Complex a,Complex b){
                return std::array<Complex,2>{(norm[1]*a-cross*b)/det,(norm[0]*b-std::conj(cross)*a)/det};
            };
            for(int c=0;c<Ch;++c){
                auto gain=project(corr[0][c],corr[1][c]);
                for(int k=0;k<2;++k)p[k].amplitude[c]=gain[k];
            }
            std::array<Frame,count> residual;
            double error=0.;
            for(int j=0;j<count;++j)for(int c=0;c<Ch;++c){
                auto& r=residual[j][c];
                r=data[j][c]-p[0].amplitude[c]*basis[0][j]-p[1].amplitude[c]*basis[1][j];
                error+=weights[j]*std::norm(r);
            }
            // A local refinement needs a credible starting neighborhood.
            if(iteration==0 && error>.65*energy)return false;
            if(iteration==updates){
                // Energy each tone explains after projecting out the other.
                double weaker=energy;
                for(int k=0;k<2;++k){
                    double power=0.;for(int c=0;c<Ch;++c)power+=std::norm(p[k].amplitude[c]);
                    weaker=std::min(weaker,power*det/norm[1-k]);
                }
                // Nearly collinear carriers can fit the input by cancelling large amplitudes.
                // Stretching advances their phases independently and can expose both tones.
                constexpr double minGramFraction=.10;
                constexpr double maxEnergyRatio=4.;
                if(det < minGramFraction*norm[0]*norm[1]){
                    double componentEnergy=0.;
                    for(int k=0;k<2;++k)
                        for(int c=0;c<Ch;++c)
                            componentEnergy+=norm[k]*std::norm(p[k].amplitude[c]);
                    if(componentEnergy>maxEnergyRatio*energy)return false;
                }
                return p[0].hz>0. && p[0].hz<.5*rate && p[1].hz>0. && p[1].hz<.5*rate &&
                       error<.10*energy && weaker>std::max(.004*energy,.8*error);
            }
            Complex d[6][count];
            for(int i=0;i<6;++i){
                Complex a{},b{};
                for(int j=0;j<count;++j){
                    const double x=double(j-half)/half;
                    if(i%3==2)d[i][j]=(x/(1.+tilt[i/3]*x))*basis[i/3][j];
                    else d[i][j]=Complex(0.,i%3==1?x*x:x)*basis[i/3][j];
                    const auto v=weights[j]*d[i][j];
                    a+=std::conj(basis[0][j])*v;b+=std::conj(basis[1][j])*v;
                }
                // Project out the two complex gains already solved above.
                const auto coeff=project(a,b);
                for(int j=0;j<count;++j)d[i][j]-=coeff[0]*basis[0][j]+coeff[1]*basis[1][j];
            }
            double normal[6][6]{},delta[6]{};
            for(int c=0;c<Ch;++c)for(int j=0;j<count;++j){
                Complex jac[6];
                for(int i=0;i<6;++i)jac[i]=p[i/3].amplitude[c]*d[i][j];
                for(int i=0;i<6;++i){
                    const auto h=weights[j]*std::conj(jac[i]);
                    delta[i]+=(h*residual[j][c]).real();
                    for(int k=0;k<=i;++k)normal[i][k]+=(h*jac[k]).real();
                }
            }
            for(int i=0;i<6;++i){
                for(int k=0;k<i;++k)normal[k][i]=normal[i][k];
                if(i%3==2){
                    normal[i][i]+=.015*energy;
                    delta[i]-=.003*energy*tilt[i/3];
                }else normal[i][i]+=energy*(i%3==1?.003:.0005);
            }
            solve(normal,delta);
            for(int k=0;k<2;++k){
                p[k].hz+=std::clamp(delta[3*k],-1.,1.)/(tau*seconds);
                p[k].slope+=std::clamp(delta[3*k+1],-.65,.65)/(pi*seconds*seconds);
                tilt[k]=std::clamp(tilt[k]+delta[3*k+2],-.65,.65);
            }
        }
        return false;
    }
};

} // namespace sbsms_live
